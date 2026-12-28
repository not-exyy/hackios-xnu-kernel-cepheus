"""Check host packets against an unmodified local copy of Xiaomi's cepheus-q-oss headers."""
from hashlib import sha256
from pathlib import Path
import subprocess
import sys
import tempfile

# MiCode/Xiaomi_Kernel_OpenSource 192eca8550f95c2eec58a474793d1d93fc1b3b67
HASHES = {
    "vidc_hfi_helper.h": "4bead9f299b7186d0af4cb40802dd4257e58553fed87186502bbfb12db169e45",
    "vidc_hfi.h": "e49f9783546e52a94cb211a84e70054e8e62c2d3e833b8dd75ec3d95104a1ba9",
    "venus_hfi.h": "84246b4317b6c87f4fc9ad7787ae93f2f555c8025ca5df93597d495dcab35556",
    "msm_media_info.h": "537129a975e52ada5f62a18100c37609c55192e88549078be4fc1091dc882d33",
}

PROLOGUE = r"""
#include <assert.h>
#include <stddef.h>
#include <string.h>
#include "venus-hfi.h"
typedef uint8_t u8;
typedef uint32_t u32;
#define SZ_4K 4096
#define SZ_1M 1048576
#define ALIGN(x,a) (((x) + (a) - 1) & ~((a) - 1))
"""

CHECKS = r"""
#define CHECK(x) _Static_assert((x), #x)
CHECK(VIDC_IFACEQ_TABLE_SIZE == VENUS_HFI_TABLE_BYTES);
CHECK(VIDC_IFACEQ_QUEUE_SIZE == VENUS_HFI_RING_BYTES);
CHECK(SHARED_QSIZE == VENUS_HFI_SHARED_BYTES);
CHECK(SHARED_QSIZE - ALIGNED_SFR_SIZE - ALIGNED_QDSS_SIZE == VENUS_HFI_QUEUE_BYTES);
CHECK(offsetof(struct hfi_queue_header, qhdr_write_idx) == 52);
CHECK(VIDC_IFACEQ_VAR_HUGE_PKT_SIZE == VENUS_HFI_RX_BYTES);
CHECK(sizeof(struct hfi_msg_session_fill_buffer_done_compressed_packet) + 4 == 76);
CHECK(sizeof(struct hfi_msg_session_empty_buffer_done_packet) == 80);
CHECK(sizeof(struct hfi_buffer_requirements) == 32);
CHECK(HFI_MSG_SYS_INIT_DONE == VENUS_HFI_SYS_INIT_DONE);
CHECK(HFI_MSG_SESSION_FILL_BUFFER_DONE == VENUS_HFI_FILL_DONE);
CHECK(HFI_MSG_SESSION_EMPTY_BUFFER_DONE == VENUS_HFI_EMPTY_DONE);
CHECK(HFI_MSG_SESSION_PROPERTY_INFO == VENUS_HFI_PROPERTY);
CHECK(HFI_MSG_SESSION_RELEASE_BUFFERS_DONE == VENUS_HFI_RELEASE_DONE);
CHECK(HFI_PROPERTY_PARAM_BUFFER_SIZE_MINIMUM == 0x20100c);
#define SAME(x) assert(sizeof(x) == c.word[0] && !memcmp(&(x), c.word, sizeof(x)))
int main(void)
{
    struct venus_hfi_cmd c;
    assert(VENUS_BUFFER_SIZE(COLOR_FMT_NV12, 1280, 720) == VENUS_HFI_NV12_BYTES);
    assert(VENUS_Y_STRIDE(COLOR_FMT_NV12, 1280) * VENUS_Y_SCANLINES(COLOR_FMT_NV12, 720)
        == VENUS_HFI_UV_OFFSET);
    struct hfi_cmd_sys_init_packet sys = {sizeof(sys), HFI_CMD_SYS_INIT, HFI_VIDEO_ARCH_OX};
    assert(!venus_hfi_sys_init(&c));
    SAME(sys);
    const u32 power[] = {sizeof(struct hfi_cmd_sys_set_property_packet)+sizeof(struct hfi_enable)+4,
        HFI_CMD_SYS_SET_PROPERTY, 1, HFI_PROPERTY_SYS_CODEC_POWER_PLANE_CTRL, 0, 0};
    assert(!venus_hfi_host_power(&c));
    SAME(power);
    const u32 debug[] = {sizeof(struct hfi_cmd_sys_set_property_packet)+sizeof(struct hfi_debug_config)+4,
        HFI_CMD_SYS_SET_PROPERTY, 1, HFI_PROPERTY_SYS_DEBUG_CONFIG,
        HFI_DEBUG_MSG_ERROR | HFI_DEBUG_MSG_FATAL, HFI_DEBUG_MODE_QUEUE, 0};
    assert(!venus_hfi_error_log(&c));
    SAME(debug);
    struct hfi_cmd_sys_session_init_packet open = {sizeof(open), HFI_CMD_SYS_SESSION_INIT,
        7, HFI_VIDEO_DOMAIN_ENCODER, HFI_VIDEO_CODEC_H264};
    assert(!venus_hfi_control(&c, 7, VENUS_HFI_OPEN));
    SAME(open);
    const u32 properties[] = {
        HFI_PROPERTY_PARAM_FRAME_SIZE, HFI_PROPERTY_PARAM_FRAME_SIZE,
        HFI_PROPERTY_PARAM_UNCOMPRESSED_FORMAT_SELECT, HFI_PROPERTY_CONFIG_FRAME_RATE,
        HFI_PROPERTY_PARAM_PROFILE_LEVEL_CURRENT, HFI_PROPERTY_PARAM_VENC_H264_ENTROPY_CONTROL,
        HFI_PROPERTY_PARAM_NAL_STREAM_FORMAT_SELECT, HFI_PROPERTY_PARAM_VENC_RATE_CONTROL,
        HFI_PROPERTY_CONFIG_VENC_TARGET_BITRATE, HFI_PROPERTY_CONFIG_VENC_INTRA_PERIOD,
        HFI_PROPERTY_CONFIG_VENC_IDR_PERIOD, HFI_PROPERTY_CONFIG_VENC_SYNC_FRAME_SEQUENCE_HEADER,
        HFI_PROPERTY_PARAM_WORK_ROUTE, HFI_PROPERTY_PARAM_WORK_MODE,
        HFI_PROPERTY_CONFIG_VENC_PERF_MODE, HFI_PROPERTY_CONFIG_VIDEOCORES_USAGE
    };
    CHECK(sizeof(properties)/sizeof(properties[0]) == VENUS_HFI_AVC_STEPS);
    for (u32 i = 0; i < VENUS_HFI_AVC_STEPS; ++i) {
        assert(!venus_hfi_avc(&c, 7, i, 6000000, 1));
        assert(c.word[1] == HFI_CMD_SESSION_SET_PROPERTY && c.word[4] == properties[i]);
        if (i == 2) assert(c.word[6] == HFI_COLOR_FORMAT_NV12);
        if (i == 4) assert(c.word[5] == HFI_H264_PROFILE_BASELINE && c.word[6] == HFI_H264_LEVEL_31);
        if (i == 7) assert(c.word[5] == HFI_RATE_CONTROL_VBR_CFR);
        if (properties[i] == HFI_PROPERTY_CONFIG_VENC_PERF_MODE)
            assert(c.word[5] == HFI_VENC_PERFMODE_MAX_QUALITY);
    }
    struct hfi_cmd_session_empty_buffer_uncompressed_plane0_packet etb = {
        .size = sizeof(etb), .packet_type = HFI_CMD_SESSION_EMPTY_BUFFER, .session_id = 7,
        .time_stamp_hi = 2, .time_stamp_lo = 3, .input_tag = 4, .packet_buffer = 0x31000000,
        .alloc_len = 0x200000, .filled_len = VENUS_HFI_NV12_BYTES };
    assert(!venus_hfi_empty(&c, 7, etb.packet_buffer, etb.alloc_len, 4, 0x200000003ull, 0));
    SAME(etb);
    struct hfi_cmd_session_fill_buffer_packet ftb = {
        .size = sizeof(ftb), .packet_type = HFI_CMD_SESSION_FILL_BUFFER, .session_id = 7,
        .output_tag = 5, .packet_buffer = 0x32000000, .alloc_len = 0x100000 };
    assert(!venus_hfi_fill(&c, 7, ftb.packet_buffer, ftb.alloc_len, 5));
    SAME(ftb);
    return 0;
}
"""


def main(folder):
    headers = {}
    for name, digest in HASHES.items():
        data = (folder / name).read_bytes()
        if sha256(data).hexdigest() != digest:
            raise SystemExit(f"Unexpected header {name}")
        headers[name] = data.decode()
    # Restrict the comparison to wire declarations, excluding Linux kernel internals.
    vidc = headers["vidc_hfi.h"]
    venus = headers["venus_hfi.h"]
    source = "\n".join((PROLOGUE, headers["msm_media_info.h"], headers["vidc_hfi_helper.h"],
                        vidc[vidc.index("#define HFI_EVENT_SESSION_SEQUENCE_CHANGED"):vidc.index("enum session_flags")],
                        venus[venus.index("#define HFI_MASK_QHDR_TX_TYPE"):venus.index("enum vidc_hw_reg")],
                        CHECKS))
    with tempfile.TemporaryDirectory() as temp:
        out = Path(temp) / "check"
        subprocess.run(["cc", "-std=gnu11", "-O2", "-I.", "-x", "c", "-", "venus-hfi.c", "-o", out],
                       input=source, text=True, cwd=Path(__file__).resolve().parent, check=True)
        subprocess.run([out], check=True)
    print("Venus wire ABI matches pinned cepheus-q-oss header fixtures")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("Pass the folder with the four reference headers listed in HASHES")
    main(Path(sys.argv[1]))
