#ifndef _SYS_REBOOT_H
#define _SYS_REBOOT_H
/* Linux reboot(2) commands; the libc wrapper adds the magic numbers. */
#define RB_AUTOBOOT 0x01234567
#define RB_HALT_SYSTEM 0xcdef0123
#define RB_POWER_OFF 0x4321fedc
#define RB_ENABLE_CAD 0x89abcdef
#define RB_DISABLE_CAD 0
int reboot(int cmd);
#endif
