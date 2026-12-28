/* Validate the actual six WCN3990 files through the driver's TLV parser. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "bt_qca_cepheus.h"

int main(void)
{
    const unsigned rom[] = {0x101, 0x200, 0x201};
    static uint8_t bytes[262144];
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t lengths[2];
        for (unsigned j = 0; j < 2; ++j) {
            uint32_t size;
            assert(fread(&size, sizeof(size), 1, stdin) == 1 && size > 0 && size <= sizeof(bytes));
            assert(fread(bytes, 1, size, stdin) == size);
            struct bt_qca_file f = bt_qca_identify(bytes, size);
            if (!j) {
                assert(f.kind == BT_QCA_PATCH && f.product == 10 && f.rom_build == rom[i]);
            } else {
                struct bt_qca_nvm n;
                assert(f.kind == BT_QCA_NVM && bt_qca_nvm_offsets(bytes, size, &n));
                assert(n.address && n.baud && n.sleep && n.hci);
                assert(n.address + 6 <= size && n.hci + 1 == n.baud && n.baud < size && n.sleep < size);
            }
            lengths[j] = size;
        }
        printf("WCN3990 ROM %#x, patch %u, NVM %u OK\n", rom[i], lengths[0], lengths[1]);
    }
    assert(getchar() == EOF);
}
