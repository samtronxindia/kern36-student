# kern36.gdb - connect gdb to a kern36 started with `make debug` (QEMU -s -S).
#   gdb -x labs/tools/kern36.gdb                     (build directory "build")
#   gdb -ex 'file /tmp/me/kernel.elf' -x labs/tools/kern36.gdb   (another O=)
# The kernel is linked at its final (higher-half) addresses, so kernel.elf's symbols are
# right as they are. The UEFI firmware and the loader run first; the kernel's page tables
# exist only after the loader has started it, so use HARDWARE breakpoints (hbreak) for
# early kernel code. User programs: add-symbol-file $(O)/user/prog/NAME (linked at 0x400000).
set pagination off
set confirm off
python
import gdb
if not gdb.current_progspace().filename:
    gdb.execute('file build/kernel.elf')
end
set architecture i386:x86-64
target remote localhost:1234
hbreak kmain
echo kern36: connected; hardware breakpoint at kmain. Type "continue".\n
