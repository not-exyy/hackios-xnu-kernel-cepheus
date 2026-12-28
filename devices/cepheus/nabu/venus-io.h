/* Private synchronous cameracaptured / XNU ABI. The two addresses are
 * user virtual addresses for copyin/copyout, valid only during this call.
 * No HFI addresses, timestamps or pointers escape the owning side. */
#ifndef CEPHEUS_VENUS_IO_H
#define CEPHEUS_VENUS_IO_H

#include <stdint.h>
#include <sys/ioccom.h>

#define VENUS_IO_DEVICE      "darwin-venus"
#define VENUS_IO_VERSION     1u
#define VENUS_IO_INPUT_SIZE  1417216u   /* 1280 x (736 Y + 368 UV) + 4096 */
#define VENUS_IO_OUTPUT_MAX  2097152u

/* One open per movie. Submit consecutive indices starting at zero.
 * On success only output_size changes, with one complete Annex B picture
 * (including SPS/PPS on the first IDR). Close on EOS or on any error. */
struct venus_io_frame {
	uint32_t version, index;
	uint64_t input_addr, output_addr;
	uint32_t input_size, output_capacity;
	uint32_t output_size, reserved; /* Both zero on entry. */
};

_Static_assert(sizeof(struct venus_io_frame) == 40, "Venus ioctl ABI");
#define VENUS_IOC_ENCODE _IOWR('V', 1, struct venus_io_frame)

#endif
