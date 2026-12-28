// Host-only MOV fixtures. Run from the repository root on macOS 15+:
// d=$(mktemp -d)
// xcrun swiftc -O -parse-as-library cepheus/nabu/verify-camera-clip.swift -o "$d/verify"
// xcrun swiftc -O -parse-as-library cepheus/nabu/test-camera-audio.swift -o "$d/test"
// "$d/test" "$d/verify"
import AVFoundation
import Foundation

private enum Fixture: String, CaseIterable {
    case tone, silence, deadRight, constant, repeated, dropout, late, gap, missing
}

@main struct TestAudio {
    static let rate = 48000
    typealias Report = [String: Any]

    // Generate independent, changing frames so the ordinary AVC checks
    // also run for a full 130 seconds without needing a phone recording.
    static func video(_ url: URL) async throws {
        let writer = try AVAssetWriter(outputURL: url, fileType: .mov)
        let input = AVAssetWriterInput(mediaType: .video, outputSettings: [
            AVVideoCodecKey: AVVideoCodecType.h264, AVVideoWidthKey: 64, AVVideoHeightKey: 64,
            AVVideoCompressionPropertiesKey: [AVVideoAllowFrameReorderingKey: false]
        ])
        let adaptor = AVAssetWriterInputPixelBufferAdaptor(assetWriterInput: input,
            sourcePixelBufferAttributes: [kCVPixelBufferPixelFormatTypeKey as String: kCVPixelFormatType_32BGRA,
                kCVPixelBufferWidthKey as String: 64, kCVPixelBufferHeightKey as String: 64])
        writer.add(input)
        precondition(writer.startWriting())
        writer.startSession(atSourceTime: .zero)
        for i in 0..<3900 {
            while !input.isReadyForMoreMediaData {
                precondition(writer.status == .writing)
                try await Task.sleep(nanoseconds: 1_000_000)
            }
            var pixel: CVPixelBuffer?
            precondition(CVPixelBufferPoolCreatePixelBuffer(nil, adaptor.pixelBufferPool!, &pixel) == 0)
            let frame = pixel!
            precondition(CVPixelBufferLockBaseAddress(frame, []) == 0)
            let base = CVPixelBufferGetBaseAddress(frame)!
            let stride = CVPixelBufferGetBytesPerRow(frame)
            for y in 0..<64 {
                for x in 0..<4 {
                    let bit = x + 4 * (y / 16)
                    memset(base + y * stride + x * 64, (i >> bit) & 1 == 0 ? 32 : 240, 64)
                }
            }
            CVPixelBufferUnlockBaseAddress(frame, [])
            precondition(adaptor.append(frame, withPresentationTime: CMTime(value: Int64(i), timescale: 30)))
        }
        writer.endSession(atSourceTime: CMTime(value: 130, timescale: 1))
        input.markAsFinished()
        await writer.finishWriting()
        precondition(writer.status == .completed)
    }

    private static func audio(_ url: URL, _ test: Fixture, seconds: Int) throws {
        let format = AVAudioFormat(standardFormatWithSampleRate: Double(rate), channels: 2)!
        var settings = format.settings
        settings[AVLinearPCMIsNonInterleaved] = false
        let file = try AVAudioFile(forWriting: url, settings: settings)
        let buffer = AVAudioPCMBuffer(pcmFormat: format, frameCapacity: AVAudioFrameCount(rate))!
        buffer.frameLength = buffer.frameCapacity
        let data = buffer.floatChannelData!
        for second in 0..<seconds {
            for n in 0..<rate {
                let i = test == .repeated ? n % (rate / 10) : second * rate + n
                let t = Double(i) / Double(rate)
                // Sweep the tone so every 100 ms interval is distinct.
                let x = Float(0.5 * sin(2 * Double.pi * (371.5 * t + 0.75 * t * t)))
                let silence = test == .silence || (test == .dropout && second == 1 && n < rate / 3)
                data[0][n] = silence ? 0 : test == .constant ? 0.25 : x
                data[1][n] = test == .deadRight ? 0 : data[0][n] / 2
            }
            try file.write(from: buffer)
        }
    }

    @available(macOS 15, *)
    private static func fixture(_ test: Fixture, directory: URL, video: AVAssetTrack) async throws -> URL {
        let result = directory.appendingPathComponent(test.rawValue + ".mov")
        let composition = AVMutableComposition()
        let seconds = test == .tone ? 130 : 3
        let length = CMTime(value: Int64(seconds), timescale: 1)
        let whole = CMTimeRange(start: .zero, duration: length)
        let v = composition.addMutableTrack(withMediaType: .video, preferredTrackID: kCMPersistentTrackID_Invalid)!
        try v.insertTimeRange(whole, of: video, at: .zero)
        if test != .missing {
            let source = directory.appendingPathComponent(test.rawValue + ".caf")
            try audio(source, test, seconds: seconds)
            let sound = AVURLAsset(url: source)
            let track = try await sound.loadTracks(withMediaType: .audio).first!
            let a = composition.addMutableTrack(withMediaType: .audio, preferredTrackID: kCMPersistentTrackID_Invalid)!
            let delay = CMTime(value: 1, timescale: 5)
            if test == .gap {
                let one = CMTime(value: 1, timescale: 1)
                try a.insertTimeRange(CMTimeRange(start: .zero, duration: one), of: track, at: .zero)
                try a.insertTimeRange(CMTimeRange(start: one + delay, end: length), of: track, at: one + delay)
            } else {
                try a.insertTimeRange(whole, of: track, at: test == .late ? delay : .zero)
            }
        }
        let export = AVAssetExportSession(asset: composition, presetName: AVAssetExportPresetPassthrough)!
        try await export.export(to: result, as: .mov)
        return result
    }

    private static func check(_ test: Fixture, _ movie: URL) throws {
        let run = Process(), pipe = Pipe()
        run.executableURL = URL(fileURLWithPath: CommandLine.arguments[1])
        run.arguments = [movie.path]
        run.standardOutput = pipe
        try run.run()
        let output = pipe.fileHandleForReading.readDataToEndOfFile()
        run.waitUntilExit()
        precondition(run.terminationStatus == 0)
        let result = try JSONSerialization.jsonObject(with: output) as! Report
        let tracks = result["audio_pcm_tracks"] as! [Report]
        precondition(result["audio_verified"] as! Bool == (test == .tone), test.rawValue)
        if test == .missing {
            precondition(tracks.isEmpty)
            return
        }
        let audio = tracks[0], channels = audio["channels"] as! [Report]
        let left = channels[0], right = channels[1]
        precondition(audio["sample_rate_hz"] as! Int == rate && channels.count == 2)
        switch test {
        case .tone:
            precondition(result["steady_30fps_130_seconds_or_more"] as! Bool)
            precondition(audio["decoded_frames"] as! Int == rate * 130)
            precondition((audio["seconds"] as! [Report]).count == 130)
            precondition(abs((left["rms"] as! Double) - 0.35355) < 0.0001)
            precondition(abs((right["peak"] as! Double) - 0.25) < 0.0001)
        case .silence: precondition(left["nonzero_samples"] as! Int == 0)
        case .deadRight: precondition(left["active"] as! Bool && !(right["active"] as! Bool))
        case .constant: precondition(left["ac_rms"] as! Double == 0 && left["rms"] as! Double > 0)
        case .repeated: precondition(left["repeated_pcm_blocks"] as! Int == 29)
        case .dropout: precondition(left["max_zero_run_seconds"] as! Double >= 0.33)
        case .late: precondition(audio["start_offset_seconds"] as! Double > 0.19)
        case .gap: precondition(audio["max_gap_seconds"] as! Double > 0.19)
        case .missing: break
        }
    }

    static func main() async throws {
        guard #available(macOS 15, *) else { fatalError("macOS 15 or newer required") }
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: false)
        defer { try? FileManager.default.removeItem(at: directory) }
        let url = directory.appendingPathComponent("source.mov")
        try await video(url)
        let asset = AVURLAsset(url: url)
        let track = try await asset.loadTracks(withMediaType: .video).first!
        for test in Fixture.allCases {
            let movie = try await fixture(test, directory: directory, video: track)
            try check(test, movie)
            print("Passed", test.rawValue)
        }
    }
}
