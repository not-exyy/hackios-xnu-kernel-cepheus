/* SPDX-License-Identifier: MIT */
#ifndef CEPHEUS_GPU_LEASE_H
#define CEPHEUS_GPU_LEASE_H
#define A640_GPU_LEASE_MAGIC 0x314c5047u
#define A640_GPU_LEASE_VERSION 1u
#define A640_LEASE_RENEWABLE 1u
enum a640_gpu_lease_op { A640_LEASE_ACQUIRE = 1, A640_LEASE_CHECK, A640_LEASE_RELEASE, A640_LEASE_RENEW };
struct a640_gpu_lease {
    uint32_t magic, version, bytes, reserved;
    uint64_t generation;
    uint32_t features;
    uint8_t header_pad[100];
    volatile uint32_t request, operation;
    uint64_t request_generation;
    uint8_t request_pad[112];
    volatile uint32_t reply, result, held, blocked;
    uint32_t cx, mx, outcome_cx, outcome_mx;
    uint64_t reply_generation;
    uint8_t reply_pad[88];
} __attribute__((aligned(128)));
_Static_assert(sizeof(struct a640_gpu_lease) == 384, "power lease shared ABI");
_Static_assert(__builtin_offsetof(struct a640_gpu_lease, request) == 128, "XNU cache line");
_Static_assert(__builtin_offsetof(struct a640_gpu_lease, reply) == 256, "RX2 cache line");
#endif
