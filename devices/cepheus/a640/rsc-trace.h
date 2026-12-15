/* SPDX-License-Identifier: MIT */
#ifndef CEPHEUS_RSC_TRACE_H
#define CEPHEUS_RSC_TRACE_H

#define CEPHEUS_RSC_GUID_FIELDS 0x16b04d71, 0x6bb8, 0x4419, 0x9e, 0xcb, 0xdf, 0xa4, 0xb4, 0x57, 0xe8, 0x14
#define CEPHEUS_RSC_MAGIC 0x32534352u
#define CEPHEUS_RSC_LEASE_ABI 0x314c5241u

enum cepheus_rsc_point { RSC_BOARD, RSC_PROBE, RSC_SEND, RSC_EFI, RSC_POINTS };

struct cepheus_rsc_sample {
    uint32_t present, id, geometry;
    uint32_t status[2], enable[2], end_status[2], end_enable[2];
};

struct cepheus_rsc_trace {
    uint32_t magic, size, probes, send_calls, triggers;
    struct cepheus_rsc_sample sample[RSC_POINTS];
    uint32_t preflight_calls, preflight_expected_addr, preflight_addr, preflight_result;
#ifdef CEPHEUS_RSC_LEASE
    uint32_t lease_abi, lease, lease_blocked;
#endif
};

#endif
