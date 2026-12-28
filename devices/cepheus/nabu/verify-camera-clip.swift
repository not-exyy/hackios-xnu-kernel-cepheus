import AVFoundation
import Foundation
import CryptoKit
import ImageIO

enum CheckError: Error {
    case usage, missingVideo, invalidDuration, decodeFailed, invalidAVC, invalidPCM
}

// Audio levels use full scale = 1.0. AC RMS removes DC, so a stuck ADC
// returning a nonzero constant cannot pass as a microphone signal.
private struct PCMLevels {
    var frames = 0, nonzero = 0, peak = 0, clipped = 0
    var sum = 0.0, squares = 0.0
    var rms: Double { sqrt(squares / Double(max(1, frames))) / 32768 }
    var acRMS: Double {
        let n = Double(max(1, frames))
        return sqrt(max(0, squares / n - (sum / n) * (sum / n))) / 32768
    }
    var active: Bool { acRMS >= 0.0001 && nonzero * 100 >= frames }
    mutating func add(_ sample: Int16) {
        let x = Double(sample)
        frames += 1
        if sample != 0 { nonzero += 1 }
        peak = max(peak, abs(Int(sample)))
        if sample == .min || sample == .max { clipped += 1 }
        sum += x
        squares += x * x
    }
    var report: [String: Any] {
        ["frames": frames, "nonzero_samples": nonzero, "clipped_samples": clipped,
         "peak": Double(peak) / 32768, "rms": rms, "ac_rms": acRMS, "active": active]
    }
}

private struct PCMChannel {
    var all = PCMLevels(), second = PCMLevels()
    var zeroRun = 0, longestZeroRun = 0
    var block = [Int16]()
    var hashes = Set<SHA256.Digest>()
    var repeats = 0, inactiveSeconds = 0

    mutating func add(_ x: Int16, rate: Int) {
        all.add(x)
        second.add(x)
        zeroRun = x == 0 ? zeroRun + 1 : 0
        longestZeroRun = max(longestZeroRun, zeroRun)
        // Check a fixed PCM interval independent of compressed packet and
        // reader boundaries. Includes non-adjacent replay of old buffers.
        block.append(x)
        if block.count == rate / 10 {
            let hash = block.withUnsafeBytes { SHA256.hash(data: $0) }
            if !hashes.insert(hash).inserted { repeats += 1 }
            block.removeAll(keepingCapacity: true)
        }
    }

    mutating func finishSecond(full: Bool) -> [String: Any] {
        if full && !second.active { inactiveSeconds += 1 }
        defer { second = PCMLevels() }
        return second.report
    }
}

@main struct CameraClipCheck {
    // Measure decoded PCM on each track's actual presentation timeline.
    // This checks timestamps and continuity, not acoustic lip sync.
    private static func pcm(_ asset: AVAsset, _ track: AVAssetTrack,
                            videoStart: Double, videoEnd: Double) async throws -> [String: Any] {
        // AVAssetReader can pad empty MOV edits with zero PCM. Inspect
        // the media segments as well as the decoded buffer timestamps.
        let edits = try await track.load(.segments)
        let media = edits.filter { !$0.isEmpty }.map { $0.timeMapping.target }
        let editGaps = zip(media.dropFirst(), media).map { $0.start.seconds - $1.end.seconds }
        guard editGaps.allSatisfy({ $0.isFinite }) else { throw CheckError.invalidPCM }
        let reader = try AVAssetReader(asset: asset)
        let output = AVAssetReaderTrackOutput(track: track, outputSettings: [
            AVFormatIDKey: kAudioFormatLinearPCM, AVLinearPCMBitDepthKey: 16,
            AVLinearPCMIsFloatKey: false, AVLinearPCMIsBigEndianKey: false,
            AVLinearPCMIsNonInterleaved: false
        ])
        output.alwaysCopiesSampleData = false
        guard reader.canAdd(output) else { throw CheckError.invalidPCM }
        reader.add(output)
        guard reader.startReading() else { throw reader.error ?? CheckError.invalidPCM }
        var channels = [PCMChannel](), seconds = [[String: Any]]()
        var rate = 0, decoded = 0, gapFrames = 0, overlapFrames = 0
        var gapCount = 0, overlapCount = 0, maxGap = 0, maxOverlap = 0
        var start = 0.0, end = 0.0
        var samples = [Int16]()
        func finishSecond(full: Bool) {
            let levels = channels.indices.map { channels[$0].finishSecond(full: full) }
            seconds.append(["index": seconds.count, "full": full, "channels": levels])
        }
        while let buffer = output.copyNextSampleBuffer() {
            let count = CMSampleBufferGetNumSamples(buffer)
            if count == 0 { continue } // Empty edits are visible in the next packet's PTS.
            let pts = CMSampleBufferGetPresentationTimeStamp(buffer).seconds
            guard pts.isFinite, let format = CMSampleBufferGetFormatDescription(buffer),
                  let asbd = CMAudioFormatDescriptionGetStreamBasicDescription(format)?.pointee,
                  asbd.mFormatID == kAudioFormatLinearPCM, asbd.mBitsPerChannel == 16,
                  asbd.mFormatFlags & kAudioFormatFlagIsSignedInteger != 0,
                  asbd.mFormatFlags & (kAudioFormatFlagIsNonInterleaved | kAudioFormatFlagIsBigEndian) == 0,
                  (1...8).contains(asbd.mChannelsPerFrame), asbd.mBytesPerFrame == 2 * asbd.mChannelsPerFrame,
                  (8000...192000).contains(asbd.mSampleRate), asbd.mSampleRate.rounded() == asbd.mSampleRate,
                  let data = CMSampleBufferGetDataBuffer(buffer) else { throw CheckError.invalidPCM }
            if decoded == 0 {
                rate = Int(asbd.mSampleRate)
                channels = Array(repeating: PCMChannel(), count: Int(asbd.mChannelsPerFrame))
                start = pts
            } else {
                guard rate == Int(asbd.mSampleRate), channels.count == Int(asbd.mChannelsPerFrame)
                    else { throw CheckError.invalidPCM }
                guard let delta = Int(exactly: ((pts - end) * Double(rate)).rounded()),
                      delta > Int.min else { throw CheckError.invalidPCM }
                if delta > 0 {
                    gapCount += 1
                    gapFrames += delta
                    maxGap = max(maxGap, delta)
                } else if delta < 0 {
                    overlapCount += 1
                    overlapFrames -= delta
                    maxOverlap = max(maxOverlap, -delta)
                }
            }
            end = pts + Double(count) / Double(rate)
            let size = count * channels.count
            guard CMBlockBufferGetDataLength(data) == 2 * size else { throw CheckError.invalidPCM }
            if samples.count < size { samples = Array(repeating: 0, count: size) }
            let copied = samples.withUnsafeMutableBytes {
                CMBlockBufferCopyDataBytes(data, atOffset: 0, dataLength: 2 * size, destination: $0.baseAddress!)
            }
            guard copied == noErr else { throw CheckError.invalidPCM }
            // Index by decoded sample count. Missing or overlapping PCM is
            // measured separately above and invalidates the timeline.
            for frame in 0..<count {
                for c in channels.indices {
                    channels[c].add(samples[frame * channels.count + c], rate: rate)
                }
                decoded += 1
                if decoded % rate == 0 { finishSecond(full: true) }
            }
        }
        guard reader.status == .completed, decoded > 0 else { throw reader.error ?? CheckError.invalidPCM }
        if decoded % rate != 0 { finishSecond(full: false) }
        let hz = Double(rate)
        let levels: [[String: Any]] = channels.map { channel in
            var result = channel.all.report
            result["max_zero_run_seconds"] = Double(channel.longestZeroRun) / hz
            result["inactive_full_seconds"] = channel.inactiveSeconds
            result["repeated_pcm_blocks"] = channel.repeats
            result["distinct_pcm_blocks"] = channel.hashes.count
            return result
        }
        let signal = decoded >= rate && channels.allSatisfy {
            $0.all.active && $0.inactiveSeconds == 0 && $0.repeats == 0 && $0.longestZeroRun < rate / 4
        }
        let mediaStart = media.first?.start.seconds ?? start
        let mediaEnd = media.last?.end.seconds ?? end
        guard mediaStart.isFinite, mediaEnd.isFinite else { throw CheckError.invalidPCM }
        let startOffset = mediaStart - videoStart, endOffset = mediaEnd - videoEnd
        let drift = endOffset - startOffset
        let maxGapSeconds = max(Double(maxGap) / hz, editGaps.max() ?? 0)
        let maxOverlapSeconds = max(Double(maxOverlap) / hz, -(editGaps.min() ?? 0))
        // Allow up to 50 ms at edit boundaries, but only one sample of
        // rounding uncertainty inside the recording.
        let timeline = max(abs(startOffset), abs(endOffset), abs(drift)) <= 0.05 &&
            max(abs(start - videoStart), abs(end - videoEnd)) <= 0.05 &&
            gapFrames + overlapFrames <= 1 && editGaps.reduce(0) { $0 + abs($1) } <= 1 / hz
        return [
            "sample_rate_hz": rate, "channel_count": channels.count, "decoded_frames": decoded,
            "first_pts": start, "end_pts": end, "duration_seconds": Double(decoded) / hz,
            "media_start_seconds": mediaStart, "media_end_seconds": mediaEnd,
            "timeline_seconds": end - start, "start_offset_seconds": startOffset,
            "end_offset_seconds": endOffset, "drift_seconds": drift,
            "pcm_gap_count": gapCount, "max_gap_seconds": maxGapSeconds,
            "missing_frames": gapFrames, "pcm_overlap_count": overlapCount,
            "edit_gap_count": editGaps.filter { $0 > 0 }.count,
            "edit_overlap_count": editGaps.filter { $0 < 0 }.count,
            "max_overlap_seconds": maxOverlapSeconds, "overlapping_frames": overlapFrames,
            "pcm_block_frames": rate / 10, "channels": levels, "seconds": seconds,
            "signal_verified": signal, "timeline_verified": timeline
        ]
    }

    // Measure the inside edges of the calibration square after presentation.
    // The white T has a dot at its upper left, so both axes are testable.
    static func target(_ image: CGImage) -> [String: Any]? {
        let w = image.width, h = image.height
        guard (w == 720 && h == 1280) || (w == 1080 && h == 2340),
              let ctx = CGContext(data: nil, width: w, height: h, bitsPerComponent: 8,
                                  bytesPerRow: w, space: CGColorSpaceCreateDeviceGray(), bitmapInfo: 0),
              let gray = ctx.data?.assumingMemoryBound(to: UInt8.self) else { return nil }
        ctx.draw(image, in: CGRect(x: 0, y: 0, width: w, height: h))
        let cx = w / 2, cy = h == 2340 ? 1123 : 640
        let radius = w / 6
        func border(dx: Int, dy: Int) -> Int? {
            // Search outward from the dark area around the glyph. The
            // border crosses the whole scan line, unlike the T's stem.
            for distance in (radius * 3 / 4)...(radius * 3 / 2) {
                let x = cx + distance * dx, y = cy + distance * dy
                var bright = 0
                let span = radius * 3 / 4
                for t in -span...span where gray[(y + t * dx) * w + x + t * dy] > 190 {
                    bright += 1
                }
                if bright >= span * 19 / 10 { return distance }
            }
            return nil
        }
        guard let left = border(dx: -1, dy: 0), let right = border(dx: 1, dy: 0),
              let top = border(dx: 0, dy: -1), let bottom = border(dx: 0, dy: 1) else { return nil }
        let width = left + right - 1, height = top + bottom - 1
        func white(_ u: Int, _ v: Int) -> Bool {
            let x = cx - left + 1 + width * (u - 8) / 240
            let y = cy - top + 1 + height * (v - 8) / 240
            return gray[y * w + x] > 128
        }
        guard white(128, 128), !white(60, 128), !white(196, 128) else { return nil }
        let upright = white(80, 60) && white(176, 60) && !white(80, 196) && !white(176, 196)
        let clearBottom = !white(36, 220) && !white(220, 220)
        let dotLeft = white(36, 36) && !white(220, 36) && clearBottom
        let dotRight = white(220, 36) && !white(36, 36) && clearBottom
        return ["inner_width": width, "inner_height": height,
                "square": abs(width - radius * 2) <= 2 && abs(height - radius * 2) <= 2,
                "upright": upright, "dot_top_left": dotLeft, "dot_top_right": dotRight]
    }

    // avc1 samples use big-endian length prefixes. Count slices from the
    // encoded pictures, independently of the requested encoder settings.
    static func avcSlices(_ sample: CMSampleBuffer) throws -> (count: Int, idr: Bool) {
        var prefixSize: Int32 = 0
        guard let format = CMSampleBufferGetFormatDescription(sample),
              CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                  format, parameterSetIndex: 0, parameterSetPointerOut: nil, parameterSetSizeOut: nil,
                  parameterSetCountOut: nil, nalUnitHeaderLengthOut: &prefixSize
              ) == noErr, [1, 2, 4].contains(prefixSize),
              let data = CMSampleBufferGetDataBuffer(sample) else { throw CheckError.invalidAVC }
        let prefix = Int(prefixSize)
        let size = CMBlockBufferGetDataLength(data)
        var offset = 0, slices = 0
        var idr = false
        // Block buffers can be fragmented. Read only the prefix and NAL
        // header, even when those bytes span two non-contiguous blocks.
        var header = [UInt8](repeating: 0, count: prefix + 1)
        while offset < size {
            guard size - offset > prefix,
                  CMBlockBufferCopyDataBytes(data, atOffset: offset, dataLength: prefix + 1,
                                             destination: &header) == noErr else { throw CheckError.invalidAVC }
            let length = header.prefix(prefix).reduce(0) { ($0 << 8) | Int($1) }
            offset += prefix
            guard length > 0, length <= size - offset, header[prefix] & 0x80 == 0 else {
                throw CheckError.invalidAVC
            }
            let type = header[prefix] & 31
            if type == 1 || type == 5 {
                slices += 1
                if type == 5 { idr = true }
            }
            offset += length
        }
        guard slices > 0 else { throw CheckError.invalidAVC }
        return (slices, idr)
    }

    static func main() async throws {
        guard CommandLine.arguments.count >= 2 else { throw CheckError.usage }
        let url = URL(fileURLWithPath: CommandLine.arguments[1])
        let asset = AVURLAsset(url: url)
        let duration = try await asset.load(.duration).seconds
        guard duration.isFinite, duration >= 2 else { throw CheckError.invalidDuration }
        let tracks = try await asset.loadTracks(withMediaType: .video)
        guard tracks.count == 1, let track = tracks.first,
              let format = try await track.load(.formatDescriptions).first else { throw CheckError.missingVideo }
        let audio = try await asset.loadTracks(withMediaType: .audio)
        let dimensions = CMVideoFormatDescriptionGetDimensions(format)
        let transform = try await track.load(.preferredTransform)
        let display = CGRect(x: 0, y: 0, width: Int(dimensions.width), height: Int(dimensions.height))
            .applying(transform).standardized
        let fourcc = CMFormatDescriptionGetMediaSubType(format)
        let codec = String(bytes: [24, 16, 8, 0].map { UInt8(truncatingIfNeeded: fourcc >> $0) },
                           encoding: .ascii) ?? String(fourcc)

        let reader = try AVAssetReader(asset: asset)
        let frames = AVAssetReaderTrackOutput(
            track: track, outputSettings: [kCVPixelBufferPixelFormatTypeKey as String: kCVPixelFormatType_32BGRA])
        frames.alwaysCopiesSampleData = false
        guard reader.canAdd(frames) else { throw CheckError.decodeFailed }
        reader.add(frames)
        guard reader.startReading() else { throw reader.error ?? CheckError.decodeFailed }

        var timestamps = [Double]()
        var patterns = Set<UInt64>()
        var images = Set<SHA256.Digest>()
        var repeated = [Int]()
        var lastFrameDuration = 0.0
        while let sample = frames.copyNextSampleBuffer() {
            guard let frame = CMSampleBufferGetImageBuffer(sample),
                  CVPixelBufferLockBaseAddress(frame, .readOnly) == kCVReturnSuccess else {
                throw CheckError.decodeFailed
            }
            defer { CVPixelBufferUnlockBaseAddress(frame, .readOnly) }
            guard let bytes = CVPixelBufferGetBaseAddress(frame)?.assumingMemoryBound(to: UInt8.self) else {
                throw CheckError.decodeFailed
            }
            let width = CVPixelBufferGetWidth(frame)
            let height = CVPixelBufferGetHeight(frame)
            let stride = CVPixelBufferGetBytesPerRow(frame)
            var pattern: UInt64 = 0
            for y in 1...15 {
                for x in 1...15 {
                    let p = (height * y / 16) * stride + (width * x / 16) * 4
                    for channel in 0...2 { pattern = (pattern &* 131) &+ UInt64(bytes[p + channel]) }
                }
            }
            patterns.insert(pattern)
            // Exclude per-row padding. A sparse grid can miss changes
            // in a dark scene even when two decoded images differ.
            var hash = SHA256()
            if stride == width * 4 {
                hash.update(bufferPointer: UnsafeRawBufferPointer(start: bytes, count: stride * height))
            } else {
                for y in 0..<height {
                    hash.update(bufferPointer: UnsafeRawBufferPointer(start: bytes + y * stride, count: width * 4))
                }
            }
            if !images.insert(hash.finalize()).inserted { repeated.append(timestamps.count) }
            timestamps.append(CMSampleBufferGetPresentationTimeStamp(sample).seconds)
            lastFrameDuration = CMSampleBufferGetDuration(sample).seconds
        }
        guard reader.status == .completed, timestamps.count >= 8, images.count > 1,
              let first = timestamps.first, let last = timestamps.last, last - first >= 1.5 else {
            throw reader.error ?? CheckError.decodeFailed
        }
        let intervals = zip(timestamps.dropFirst(), timestamps).map { $0 - $1 }
        guard intervals.allSatisfy({ $0.isFinite && $0 > 0 }) else { throw CheckError.decodeFailed }
        let gaps = intervals.sorted()
        let videoEnd = last + (lastFrameDuration.isFinite && lastFrameDuration > 0
                               ? lastFrameDuration : gaps[gaps.count / 2])
        var pcmTracks = [[String: Any]]()
        for sound in audio {
            pcmTracks.append(try await pcm(asset, sound, videoStart: first, videoEnd: videoEnd))
        }
        let signal = pcmTracks.count == 1 && pcmTracks[0]["signal_verified"] as? Bool == true
        let timeline = pcmTracks.count == 1 && pcmTracks[0]["timeline_verified"] as? Bool == true
        // Use the entire presentation timeline, including late starts and
        // pauses. A nominal rate from the track header cannot show stalls.
        // Bound memory use for corrupt media claiming an enormous empty timeline.
        guard duration <= Double(timestamps.count + 60) else { throw CheckError.invalidDuration }
        var windows = [Int](repeating: 0, count: Int(ceil(duration / 10)))
        var seconds = [Int](repeating: 0, count: Int(duration))
        for t in timestamps where t >= 0 && t < duration { windows[Int(t / 10)] += 1 }
        for t in timestamps where t >= 0 && t < Double(seconds.count) {
            seconds[Int(t)] += 1
        }
        let fps = Double(timestamps.count) / duration
        let steady = duration >= 60 && abs(fps - 30) <= 0.1 &&
            seconds.allSatisfy { (29...31).contains($0) } && gaps.last! <= 0.050001 &&
            repeated.isEmpty
        var result: [String: Any] = [
            "frames_per_full_second": seconds,
            "min_frames_per_full_second": seconds.min()!,
            "max_frames_per_full_second": seconds.max()!,
            "seconds_29_to_31": seconds.filter { (29...31).contains($0) }.count,
            "gaps_over_50ms": gaps.filter { $0 > 0.050001 }.count,
            "steady_30fps_one_minute_or_more": steady,
            "steady_30fps_130_seconds_or_more": steady && videoEnd - first >= 130,
            "estimated_video_bps": try await track.load(.estimatedDataRate),
            "frames_per_10s_including_partial_tail": windows,
            "p95_frame_gap_seconds": gaps[(95 * gaps.count - 1) / 100],
            "gaps_over_150ms": gaps.filter { $0 > 0.150001 }.count,
            "max_frame_gap_seconds": gaps.last!,
            "transform": [transform.a, transform.b, transform.c, transform.d, transform.tx, transform.ty],
            "audio_tracks": audio.count, "codec": codec, "duration_seconds": duration,
            "audio_pcm_tracks": pcmTracks, "audio_signal_verified": signal,
            "audio_timeline_verified": timeline, "audio_verified": signal && timeline,
            "video_duration_seconds": videoEnd - first,
            "width": dimensions.width, "height": dimensions.height,
            "display_width": display.width, "display_height": display.height,
            "decoded_frames": timestamps.count, "distinct_pixel_samples": patterns.count,
            "distinct_decoded_images": images.count,
            "repeated_frame_indices_zero_based": repeated,
            "decoded_fps": fps,
            "first_video_pts": first, "last_video_pts": last,
        ]
        if fourcc == kCMVideoCodecType_H264 {
            // Sync flags must be read from the compressed samples. Decoded
            // pixel buffers are independently displayable even for P frames.
            let encodedReader = try AVAssetReader(asset: asset)
            let encoded = AVAssetReaderTrackOutput(track: track, outputSettings: nil)
            encoded.alwaysCopiesSampleData = false
            guard encodedReader.canAdd(encoded) else { throw CheckError.decodeFailed }
            encodedReader.add(encoded)
            guard encodedReader.startReading() else { throw CheckError.decodeFailed }
            var seek = [Double]()
            var encodedCount = 0, idrCount = 0
            var sliceCounts = [String: Int]()
            while let sample = encoded.copyNextSampleBuffer() {
                // Empty edit/discontinuity markers are not video frames.
                let count = CMSampleBufferGetNumSamples(sample)
                if count == 0 { continue }
                let pts = CMSampleBufferGetPresentationTimeStamp(sample).seconds
                guard count == 1, pts.isFinite else { throw CheckError.decodeFailed }
                let info = CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: false)
                    as? [[String: Any]]
                if (info?.first?[kCMSampleAttachmentKey_NotSync as String] as? Bool) != true {
                    seek.append(pts)
                }
                let slices = try avcSlices(sample)
                sliceCounts[String(slices.count), default: 0] += 1
                if slices.idr { idrCount += 1 }
                encodedCount += count
            }
            guard encodedReader.status == .completed else { throw CheckError.decodeFailed }
            result["encoded_samples"] = encodedCount
            result["avc_slice_count_histogram"] = sliceCounts
            result["avc_idr_samples"] = idrCount
            result["sync_samples"] = seek.count
            if !seek.isEmpty {
                let edges = [0.0] + seek.sorted() + [duration]
                result["max_seek_interval_including_tail_seconds"] =
                    zip(edges.dropFirst(), edges).map { $0 - $1 }.max()!
            }
            // AVC parameter sets provide independent evidence of the actual
            // profile and entropy coding, even if the encoder ignores a hint.
            var bytes: UnsafePointer<UInt8>?
            var size = 0
            func parameterSet(_ index: Int) -> [UInt8] {
                guard CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                    format, parameterSetIndex: index, parameterSetPointerOut: &bytes,
                    parameterSetSizeOut: &size, parameterSetCountOut: nil, nalUnitHeaderLengthOut: nil
                ) == noErr, let address = bytes else { return [] }
                return Array(UnsafeBufferPointer(start: address, count: size))
            }
            let sps = parameterSet(0), pps = parameterSet(1)
            if sps.count >= 4 && sps[0] & 31 == 7 {
                result["avc_profile_idc"] = Int(sps[1])
                result["avc_level_idc"] = Int(sps[3])
            }
            // For PPS and SPS identifiers both zero (two initial ue(0)
            // values), entropy_coding_mode_flag is the following bit.
            if pps.count >= 2 && pps[0] & 31 == 8 && pps[1] & 0xc0 == 0xc0 {
                result["avc_entropy"] = pps[1] & 0x20 == 0 ? "CAVLC" : "CABAC"
            }
        }
        if CommandLine.arguments.count > 2 {
            let generator = AVAssetImageGenerator(asset: asset)
            generator.appliesPreferredTrackTransform = true
            // Keep the three samples in disjoint time windows, even on long GOPs.
            generator.requestedTimeToleranceBefore = CMTime(value: 1, timescale: 5)
            generator.requestedTimeToleranceAfter = CMTime(value: 1, timescale: 5)
            var checks = [String: [String: Any]]()
            for second in 1...3 {
                let time = CMTime(seconds: Double(second), preferredTimescale: 600)
                let (image, actual) = try await generator.image(at: time)
                guard abs(actual.seconds - time.seconds) <= 0.201 else { throw CheckError.decodeFailed }
                if var sample = target(image) {
                    sample["sample_seconds"] = actual.seconds
                    checks["movie_\(second)s"] = sample
                }
            }
            for path in CommandLine.arguments.dropFirst(2) {
                let url = URL(fileURLWithPath: path)
                if let source = CGImageSourceCreateWithURL(url as CFURL, nil),
                   let image = CGImageSourceCreateImageAtIndex(source, 0, nil) {
                    checks[url.deletingLastPathComponent().lastPathComponent] = target(image)
                }
            }
            result["calibration"] = checks
        }
        let data = try JSONSerialization.data(withJSONObject: result, options: [.sortedKeys, .prettyPrinted])
        FileHandle.standardOutput.write(data + Data([10]))
    }
}
