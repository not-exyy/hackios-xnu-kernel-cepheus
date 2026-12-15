#!/usr/bin/env python3
"""Exercise the RAM U-Boot RPMh entry points on a host MMIO model."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


def function(source, name):
    match = re.search(r'^static \w+ ' + name + r'\([^;]*?\n\{.*?^\}', source, re.M | re.S)
    if match is None:
        raise ValueError(f'Missing definition of {name}')
    return match[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('uboot', type=Path, help='Source directory of the RO U-Boot provider')
    drivers = parser.parse_args().uboot / 'drivers/soc/qcom'
    rsc = (drivers / 'rpmh-rsc.c').read_text()
    rpmh = (drivers / 'rpmh.c').read_text()
    defs = '\n'.join(re.findall(r'^#define CMD_MSGID_.*$', rsc, re.M))
    source = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
typedef uint32_t u32;
#define BIT(n) (1u << (n))
#define debug(...) ((void)0)
#define log_debug(...) ((void)0)
enum rpmh_state { RPMH_SLEEP_STATE, RPMH_WAKE_ONLY_STATE, RPMH_ACTIVE_ONLY_STATE };
enum { RSC_DRV_CMD_ENABLE, RSC_DRV_CMD_WAIT_FOR_CMPL, RSC_DRV_CMD_MSGID,
       RSC_DRV_CMD_ADDR, RSC_DRV_CMD_DATA, REGISTER_COUNT };
struct tcs_cmd { u32 addr, data; };
struct tcs_request { bool is_read, wait_for_compl; int num_cmds; struct tcs_cmd *cmds; };
struct rpmh_request { struct tcs_request msg; };
struct rsc_drv {
    unsigned regs[REGISTER_COUNT];
    u32 registers[REGISTER_COUNT], addr_slots;
    unsigned transfers;
};
struct rpmh_ctrlr { struct rsc_drv drv; };
struct udevice { struct rpmh_ctrlr *controller; };
#define ctrlr_to_drv(ctrlr) (&(ctrlr)->drv)
static struct rpmh_ctrlr *get_rpmh_ctrlr(const struct udevice *dev) { return dev->controller; }
static u32 read_tcs_reg(struct rsc_drv *drv, unsigned reg, int tcs_id) {
    assert(tcs_id == 0);
    return drv->registers[reg];
}
static void write_tcs_reg(struct rsc_drv *drv, unsigned reg, int tcs_id, u32 value) {
    assert(tcs_id == 0);
    drv->registers[reg] = value;
}
static void write_tcs_cmd(struct rsc_drv *drv, unsigned reg, int tcs_id, int slot, u32 value) {
    assert(tcs_id == 0 && slot >= 0 && slot < 16);
    if (reg == RSC_DRV_CMD_ADDR && value)
        drv->addr_slots |= BIT(slot);
}
'''
    source += '\n' + defs + '\n' + function(rsc, '__tcs_buffer_write')
    source += r'''
static int rpmh_rsc_send_data(struct rsc_drv *drv, const struct tcs_request *msg) {
    drv->transfers++;
    __tcs_buffer_write(drv, 0, 0, msg);
    return -37;
}
'''
    source += '\n' + function(rpmh, '__rpmh_write')
    source += r'''
int main(void) {
    struct rpmh_ctrlr controller = { .drv.regs = {0, 1, 2, 3, 4} };
    struct udevice dev = { &controller };
    struct rsc_drv *drv = &controller.drv;
    struct tcs_cmd command = { .addr = 0x30000, .data = 2 };
    struct rpmh_request request = { .msg = { false, true, 1, &command } };

    drv->registers[RSC_DRV_CMD_ENABLE] = 0x3ff;
    int sleep = __rpmh_write(&dev, RPMH_SLEEP_STATE, &request);
    int wake = __rpmh_write(&dev, RPMH_WAKE_ONLY_STATE, &request);
    printf("SLEEP rc=%d WAKE rc=%d transfers=%u\n", sleep, wake, drv->transfers);
    assert(sleep == 0 && wake == 0 && drv->transfers == 0);
    assert(__rpmh_write(&dev, RPMH_ACTIVE_ONLY_STATE, &request) == -37);
    printf("ACTIVE address slots written=%#x CMD_ENABLE=%#x (initial 0x3ff)\n",
        drv->addr_slots, drv->registers[RSC_DRV_CMD_ENABLE]);
    assert(drv->transfers == 1 && drv->addr_slots == 1 && drv->registers[RSC_DRV_CMD_ENABLE] == 0x3ff);

    drv->registers[RSC_DRV_CMD_ENABLE] = 0;
    drv->addr_slots = 0;
    assert(__rpmh_write(&dev, RPMH_ACTIVE_ONLY_STATE, &request) == -37);
    printf("ACTIVE address slots written=%#x CMD_ENABLE=%#x (initial 0)\n",
        drv->addr_slots, drv->registers[RSC_DRV_CMD_ENABLE]);
    assert(drv->transfers == 2 && drv->addr_slots == 1 && drv->registers[RSC_DRV_CMD_ENABLE] == 1);
}
'''
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory)
        (path / 'model.c').write_text(source)
        subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                        str(path / 'model.c'), '-o', str(path / 'model')], check=True)
        subprocess.run([str(path / 'model')], check=True)


if __name__ == '__main__':
    main()
