/* Compile one real local GPIO user per process with the generated cepheus table.
 * The fake mapping deliberately differs from the physical address. */
#include "fakekernel.h"
#include <assert.h>

#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#define DARWIN_MMIO_TEST 1
#define VM_WIMG_IO 2
#include "board/board.c"

#define BIAS 0x40000000UL
static vm_offset_t last_read;
uint32_t TEST_RD(vm_offset_t address) { last_read = address; return 1; }
void TEST_WR(vm_offset_t address, uint32_t value) { assert(0 && "unexpected GPIO write"); }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size) { return BIAS + phys; }
vm_offset_t ml_io_map_unmappable(vm_offset_t phys, vm_size_t size, unsigned int flags) {
    assert(flags == VM_WIMG_IO);
    return ml_io_map(phys, size);
}

#if defined(BUTTON)
#include "board/buttons.c"
#elif defined(TOUCH)
#include "board/ftm5_cepheus.c"
#elif defined(AMP)
#include "board/cs35l41_cepheus.c"
#endif

static void check_pin(unsigned index, vm_offset_t expected) {
    assert(GPIO_CFG(index) == BIAS + expected);
    assert(GPIO_IO(index) == BIAS + expected + 4);
    assert(gpio_get(index));
    assert(last_read == BIAS + expected + 4);
}

int main(void) {
    board = "cepheus";
    assert(BOARD() && BOARD()->pins.offsets && BOARD()->pins.offsets[0]);
#if defined(BUTTON)
    ringer_input(BOARD(), false);
    assert(last_read == BIAS + 0x03961004);
    check_pin(0, 0x03961000);   /* AI key, GPIO97 mapped as index zero */
#elif defined(TOUCH)
    struct gpio_mapping pins;
    assert(map_gpio(&pins, SDA_REG, 0x1008));
    sda_reg = pins.reg;
    check_pin(SDA, 0x03d37000);
    check_pin(SCL, 0x03d38000);
#elif defined(AMP)
    assert(need_pins());
    assert(reset_reg == BIAS + 0x03959000);
    check_pin(PIN_SDA, 0x03d33000);
    check_pin(PIN_SCL, 0x03d34000);
#endif
}
