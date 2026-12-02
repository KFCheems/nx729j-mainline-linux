// SPDX-License-Identifier: GPL-2.0-only
/*
 * nx-reboot-bl: Hands-free reboot into Qualcomm ABL fastboot mode on NX729J.
 * Requires CONFIG_NVMEM_REBOOT_MODE=y + CONFIG_NVMEM_SPMI_SDAM=y and the
 * PM8550 SDAM reboot-mode node in sm8550-nubia-nx729j.dts.
 */
#define _GNU_SOURCE
#include <linux/reboot.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    const char *mode = (argc > 1) ? argv[1] : "bootloader";
    sync();
    long rc = syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
                      LINUX_REBOOT_CMD_RESTART2, mode);
    if (rc != 0) {
        perror("reboot(RESTART2)");
        return 1;
    }
    return 0;
}
