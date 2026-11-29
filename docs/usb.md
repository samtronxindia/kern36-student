# USB: xHCI host controller, hubs, keyboards, mass storage

Files: `kernel/drivers/usb/{xhci,core,hub,hid,msc}.c`, `kernel/drivers/usb/usb_internal.h`
(the stack's internal interface), `kernel/include/kernel/usb.h` (what the rest of the kernel
calls), `keyboard_inject()` in `kernel/drivers/ps2kbd.c`, `user/bin/lsusb.c`, tests in
`kernel/tests/usb/`.

What it does: finds every xHCI controller, takes it over from the firmware, enumerates what
is plugged in (through hubs too), turns **USB keyboards** into the same input as the PS/2
keyboard, turns **USB sticks** into block devices `usb0`, `usb0p1`, ... (usable as the root
file system), and handles plugging and unplugging at any time. Everything else is enumerated,
listed by `lsusb` and left alone.

## 1. The USB model in five minutes

- **Host and devices.** USB is a tree with exactly one master: the host. A device never
  speaks unless the host asks it to (even a keyboard is *polled*: the host asks it about every
  8 ms "anything new?"). The root of the tree is the **host controller**; its built-in ports
  form the **root hub**. External **hubs** add more ports (at most 5 hubs in a chain).
- **Speeds.** Low (1.5 Mbit/s, old keyboards and mice), full (12), high (480: USB 2.0),
  super (5 Gbit/s and more: USB 3.x). A USB 3 connector is really two ports: a USB 2 one and a
  USB 3 one with separate wires; a device uses one of them.
- **Endpoints.** A device has numbered endpoints, each one way (IN = to the host, OUT = from
  the host), except endpoint 0, the **control endpoint**, which every device has and which
  goes both ways. Endpoint types: *control* (requests with a reply: "give me your
  descriptor"), *bulk* (lots of data, no timing promise: sticks), *interrupt* (small data with
  a guaranteed polling interval: keyboards, hub status), *isochronous* (streaming with a
  bandwidth reservation, no retries: audio, webcams; **not supported here**).
- **Descriptors.** A device describes itself with descriptors read through endpoint 0: the
  *device descriptor* (vendor/product ID, class), one or more *configuration descriptors*
  (each containing *interface* descriptors, each followed by its *endpoint* descriptors and
  class-specific ones), and *string descriptors* (names, in UTF-16). A **class** (HID, mass
  storage, hub, ...) is a standard protocol, so one driver works for every vendor's
  keyboard or stick. Drivers bind to **interfaces**, not to devices: a keyboard with a
  built-in touchpad is one device with two interfaces.

## 2. How xHCI works

The xHCI controller (eXtensible Host Controller Interface 1.2, the only USB controller type
supported: it handles every speed) is programmed almost entirely through memory it reads and
writes by DMA. The registers are few: capability registers (sizes, features), operational
registers (run/stop, status, one `PORTSC` per root port), runtime registers (the interrupter)
and an array of **doorbells**.

- **TRB** (Transfer Request Block): a 16-byte record: 8 bytes of pointer or data, 4 bytes of
  length/status, 4 bytes of control. The control word holds the TRB **type** (bits 15:10) and
  the **cycle bit** (bit 0).
- **Rings.** A ring is an array of TRBs used as a circular queue between a producer and a
  consumer. Ownership is decided by the cycle bit: the producer writes TRBs with its current
  *producer cycle state*; the consumer processes a TRB only if its cycle bit matches the
  consumer's expected value. The last TRB of a ring is a **Link TRB** pointing back to the
  start, with *Toggle Cycle* set, so each lap flips the meaning of the cycle bit and stale
  TRBs from the previous lap are never mistaken for new ones. Here every ring is one 4 KiB
  page: 255 usable TRBs plus the Link TRB.
  - the **command ring** (we produce, the controller consumes): Enable Slot, Address Device,
    Configure Endpoint, Stop Endpoint, ... Ring doorbell 0 to make it look.
  - one **transfer ring per endpoint** (we produce): the TRBs describing data transfers.
    Ring the device's doorbell with the endpoint's number to make it look.
  - the **event ring** (the controller produces, we consume): completion events for
    commands and transfers, and *port status change* events. It has no Link TRB; the
    controller wraps by itself and we tell it how far we got by writing `ERDP`.
- **Device slots and contexts.** Each device gets a **slot** (Enable Slot returns its
  number). The **DCBAA** (Device Context Base Address Array) has one pointer per slot to the
  device's **output context**: the controller's own view of the device, a *slot context*
  (speed, route through hubs, address, state) followed by up to 31 *endpoint contexts*
  (type, max packet size, interval, the transfer ring's dequeue pointer, state: running,
  halted, stopped). We never write the output context; to change it we fill an **input
  context** (the same layout plus an *input control context* with "add"/"drop" bits per
  context) and pass it to a command (Address Device, Configure Endpoint, Evaluate Context).
- An endpoint is addressed by its **DCI** (Device Context Index): 1 = endpoint 0, then
  `2 * number + (1 if IN)`, so endpoint 0x81 (1 IN) is DCI 3, 0x02 (2 OUT) is DCI 4.

### Start-up (`xhci_start`, in this order)
1. PCI: wake the function (D3 to D0), enable memory decoding and bus mastering, map BAR0.
2. **BIOS handoff** (USB Legacy Support capability): the firmware drives the controller for
   its own keyboard support; we set "OS owned" and wait up to 1 s for "BIOS owned" to clear
   (taken anyway, with a warning, after that), then disable its SMIs.
3. Read the **Supported Protocol** capabilities: which root ports are USB 2 and which USB 3
   (and their speed tables). On Intel 7/8/9-series chipsets switch the shared ports from
   EHCI to xHCI.
4. Halt, wait for Controller Not Ready to clear, **reset** (HCRST), wait again (all bounded).
5. Allocate the DCBAA, the **scratchpad buffers** if the controller asks for them (memory it
   keeps for itself; required), the command ring, the event ring and its segment table;
   program them; set Max Device Slots; **run**.
6. Interrupts, best first: **MSI-X**, **MSI** (a vector from `irq_alloc_vector`), **INTx**
   (through the ACPI layer's `irq_register_pci`, weakly linked), else **polling** from the
   timer tick. Each mode is verified by a No-Op command that must raise an interrupt within
   100 ms, otherwise the next mode is tried. Whatever the mode, the 1 kHz tick also looks at
   the event ring (a safety net for lost interrupts) and checks the controller's health
   every 128 ms. `usb=poll|intx|msi|msix` on the kernel command line forces a mode.
7. Power the root ports (if the controller has port power control) and look at each one.

### The life of a control transfer
`GET_DESCRIPTOR(device, 18 bytes)`: the 8-byte *setup packet* is
`80 06 00 01 00 00 12 00` (bmRequestType 0x80 = IN/standard/device, bRequest 6, wValue
0x0100 = device descriptor index 0, wIndex 0, wLength 18). `xhci_submit` puts three TRBs on
endpoint 0's ring (`d0..d3` are the four 32-bit words):

| TRB | d0, d1 | d2 | d3 |
|---|---|---|---|
| Setup Stage | the 8 setup bytes (Immediate Data) | 8 (length) | type 2, IDT, TRT = 3 (IN data stage) |
| Data Stage | buffer physical address | 18 | type 3, DIR = IN, ISP (interrupt on short packet) |
| Status Stage | 0 | 0 | type 4, DIR = OUT (opposite of the data), IOC (interrupt on completion) |

The first TRB is written with the *wrong* cycle bit and flipped last, so the controller never
sees half a transfer. Then `doorbell(slot, 1)`. The controller runs the three stages on the
wire (SETUP packet, IN packets until 18 bytes or a short packet, a zero-length OUT handshake)
and writes a **Transfer Event** on the event ring: the address of the Status TRB, a
**completion code** (1 Success, 6 Stall, 4 Transaction Error, 13 Short Packet...), the slot
and the DCI. The interrupt handler (or the tick) runs `xhci_process_events`, which matches
the event to the one outstanding transfer of that endpoint (`ep->cur`) and marks it done; the
caller, spinning in `xhci_wait`, sees `done` and returns. If the device answered with fewer
bytes, a Short Packet event for the Data TRB comes first and gives the real length.

Bulk and interrupt transfers are a single **Normal TRB** (buffer address, length, ISP | IOC):
the stack keeps every transfer within 64 KiB and never across a 64 KiB boundary, which is
what one TRB allows.

### Errors and timeouts
- **Stall** (the device refuses a request or has a problem with an endpoint): the endpoint
  is *Halted* in the controller. Reset Endpoint, then Set TR Dequeue Pointer past the failed
  TD. For bulk/interrupt endpoints the device side also needs `CLEAR_FEATURE(ENDPOINT_HALT)`
  and the host side a fresh endpoint context (data toggle 0): `usb_clear_halt`.
- **Timeout**: every wait has one (control 1-5 s, mass-storage data 20 s, commands 5 s). On
  expiry the endpoint is stopped (Stop Endpoint), the transfer fails with `-ETIMEDOUT` and
  its TRBs are skipped (Set TR Dequeue Pointer). A command that times out is aborted through
  `CRCR.CA`; if the command ring does not stop, the controller is declared dead.
- **Dead controller** (Host System Error, Host Controller Error, registers reading all
  ones): all its devices fail at once with `-ESHUTDOWN` and are removed; no restart.

## 3. Enumeration, step by step (`usb_new_device`, `root_port_work`, `hub.c`)
1. A port reports a connection (Port Status Change Event, or a hub's status endpoint).
2. **Debounce**: wait 100 ms; the connection must still be there and unchanged (USB 2.0
   7.1.7.3).
3. **Port reset** (USB 2 ports need it to become enabled; USB 3 ports get a hot reset, a warm
   reset if the link is stuck). Wait for "reset done" (bounded, 3 attempts), read the speed.
   Then 10 ms of **reset recovery** (TRSTRCY).
4. **Enable Slot** gives a slot number.
5. Input context: slot context (speed, **route string** = the hub port at each tier, 4 bits
   per tier, the root port number, and for a low/full-speed device behind a high-speed hub
   the hub's slot and port: its *transaction translator*), endpoint 0 context with a guessed
   max packet size (8 for low/full speed, 64 high, 512 super). **Address Device**: the
   controller picks an address and sends `SET_ADDRESS` itself. Then 2 ms of set-address
   recovery (USB 2.0 9.2.6.3).
6. `GET_DESCRIPTOR(device, 8 bytes)`: byte 7 is endpoint 0's real max packet size; if the
   guess was wrong, **Evaluate Context** fixes it. Then the full 18-byte device descriptor.
7. The configuration descriptor: first 9 bytes (to learn the total length), then all of it;
   then the language list and the manufacturer/product/serial strings.
8. Parse interfaces and endpoints (alternate setting 0); give each non-isochronous endpoint a
   transfer ring; **Configure Endpoint**; `SET_CONFIGURATION`.
9. **Bind drivers**: for each interface the first driver whose ID table matches and whose
   `probe` accepts it: hub (class 09), HID keyboard (class 03, boot keyboards or any HID
   interface whose report descriptor has a keyboard collection), mass storage (class 08,
   SCSI or RBC over Bulk-Only). Others: "no driver, left alone", still listed by `lsusb`.

A failure at any step is logged, the slot is disabled and freed, and the device is retried
once; then the port is ignored until the device is unplugged. **Hubs** (`hub.c`): read the
hub descriptor; tell the controller (slot context: Hub, number of ports, TT think time,
multi-TT; `SET_HUB_DEPTH` for USB 3 hubs); power every port and wait bPwrOn2PwrGood (at
least 100 ms); then each port is handled like a root port, through hub class requests
(`GET_STATUS`, `SET_FEATURE(PORT_RESET)`, `CLEAR_FEATURE(C_PORT_*)`).

Who does this: at boot, `usb_init` (called by `kmain` before the root file system is
mounted) enumerates everything that is present, bounded (it stops as soon as nothing has
changed for 200 ms, after 3 s if a USB 3 link is still training, after 15 s in any case).
After boot the kernel thread **`usbd`** does it: interrupt handlers only record what changed
and wake `usbd`, which sleeps between events and also re-checks every root port once a second
(in case an event was lost).

## 4. A key press, from the keyboard to the shell
1. The keyboard's interrupt IN endpoint always has one transfer queued (8 bytes, boot
   protocol: `[modifiers, 0, key1 .. key6]`, the HID usage codes of the keys held down). The
   controller polls the keyboard at its interval (e.g. every 8 ms) and gets NAKs until a key
   changes.
2. Press `a`: the keyboard answers `00 00 04 00 00 00 00 00` (usage 0x04 = A). The controller
   writes a Transfer Event and raises the MSI-X interrupt.
3. `xhci_irq` acknowledges the interrupt, `xhci_process_events` finds the event, completes the
   transfer and calls its completion callback `report_done` (`hid.c`, interrupt context).
4. `handle_report` compares the keys with the previous report: 0x04 is new, so it is a press.
   `key_bytes` translates it exactly as the PS/2 driver translates scan codes (US layout,
   Shift, Caps Lock on letters only, Ctrl+letter = 0x01..0x1a, arrows and Home/End/Ins/Del/
   PgUp/PgDn as `ESC [ A` ... `ESC [ 6 ~`, keypad with Num Lock; F-keys produce nothing).
5. `keyboard_inject("a", 1)` (`ps2kbd.c`): **the same entry point the PS/2 bytes use**: if
   the terminal has installed its input hook, the bytes go to it (`tty.c` `kbd_input`: the
   line discipline, echo, line editing, Ctrl+C), otherwise into the keyboard buffer that the
   kernel shell reads.
6. The callback re-queues the transfer. Release: `00 00 00 ...`: nothing to type, the key
   stops repeating.
- **Typematic repeat**: USB keyboards do not repeat keys; the timer tick (`hid_tick`) does:
  500 ms delay, then about 30 characters per second, while the key stays down.
- **LEDs**: Caps/Num/Scroll Lock state is shared by all USB keyboards; a change is sent to
  every keyboard with `SET_REPORT(output)` on endpoint 0, asynchronously (never waits in
  interrupt context). Keyboards that stall it, or do not answer within 2 s (`usbd` then
  aborts the request so endpoint 0 is free again), are not asked again.
- **Report protocol**: keyboards without the boot interface (or with `usbkbd=report`) are
  driven by parsing their HID report descriptor (modifier bits, key array or key bitmap for
  n-key rollover, report IDs, the LED output report). Only one keyboard interface per device
  is used (many keyboards repeat their keys on a second interface).

## 5. A disk read, as SCSI inside USB (`msc.c`)
A stick speaks **SCSI** commands wrapped by the **Bulk-Only Transport** on two bulk
endpoints. `block_read(usb0, lba 2048, 8 sectors)` becomes `READ(10)` (opcode 0x28, the LBA
and the count big-endian), sent in three bulk transfers:
1. **CBW** (Command Block Wrapper, 31 bytes OUT): `USBC`, a tag, the expected data length
   (4096), direction IN, LUN 0, and the 10-byte CDB.
2. **Data** (4096 bytes IN) into a 64 KiB DMA buffer aligned to 64 KiB (requests are split
   into 64 KiB pieces), copied to the caller.
3. **CSW** (Command Status Wrapper, 13 bytes IN): `USBS`, the same tag, the residue, a
   status: 0 passed, 1 failed (then `REQUEST SENSE` says why: sense key, ASC/ASCQ), 2 phase
   error.
Probe: `GET MAX LUN`, `INQUIRY` (only direct-access devices are used), `TEST UNIT READY` until
ready (at most 5 s), `READ CAPACITY(10)` (and `(16)` when the disk has 2^32 blocks or more),
`MODE SENSE(6)` for write protection. Then `block_register("usbN")` and partition scanning
(GPT or MBR: `usbNp1`, ...). Reads and writes use `READ/WRITE(10)`, or `(16)` beyond LBA
2^32; `block_flush` sends `SYNCHRONIZE CACHE(10)` (a stick that refuses it is not asked
again). 512- and 4096-byte logical blocks work. Errors: a STALL during the data stage is
cleared and the CSW still read; a bad CSW, a phase error, a transport error or a timeout
gets **reset recovery** (Bulk-Only Mass Storage Reset + clearing both endpoints); a command
is retried (UNIT ATTENTION, transient errors) at most 3 times and at most 2 timeouts.
All of it is synchronous and polled, like AHCI and NVMe: block I/O never sleeps.

## 6. Hotplug and surprise removal
- **Plug in**: the port reports a connection, `usbd` enumerates as above. A stick becomes
  `usb0` again if the same stick (or one without partitions) comes back and nothing is
  mounted from the old one; otherwise the next free name.
- **Unplug**: on a root port the Port Status Change event (in the interrupt handler) marks
  the device and everything behind it **gone** at once: every waiting transfer fails with
  `-ENODEV` immediately. Behind a hub, the hub reports it on its status endpoint; a transfer
  waiting for a device behind a hub also asks the hub every 100 ms. Then `usbd` removes the
  devices, children first: Disable Slot (after which the controller no longer touches the
  device's memory), the drivers' `disconnect`, then the rings, contexts and buffers are
  freed (the tests check that DMA pages, device structs and slots return to their baseline).
- A **removed stick** keeps its `struct block_device` (the block layer cannot unregister
  one: a mounted file system and open `/dev` nodes point at it); it is marked dead and every
  read/write/flush returns `-EIO`. A file system mounted from it gets I/O errors and can
  still be unmounted. If it was the root file system, the system keeps running but cannot
  read or write files any more.
- A removed keyboard simply stops typing.

## 7. Command line, integration, `lsusb`
- `usb=off`: the controller is not touched (one log line). `usb=poll|intx|msi|msix`: force
  an interrupt mode; `usb=debug` (or `usb=msi,debug`): verbose log. `usbkbd=report`: drive
  boot keyboards through their report descriptor (for testing the parser).
- Integration: one call, `usb_init(bi)` in `kmain`, after `nvme_init()` (so `usb0` gets its
  name after the internal disks) and before `vfs_mount_root()` (so the root file system can be
  on a stick). `usbd` starts by itself at the first timer tick that finds the idle thread
  running (that is after `init` got PID 1; the ACPI layer starts `acpid` the same way);
  `usb_start()` may be called explicitly instead. With no controller `usb_init` returns
  silently after one PCI scan.
- In the **kernel shell fallback** (no init program, no scheduler) keyboards are polled from
  `keyboard_getchar` (`usb_poll`); devices plugged in later are not seen there (no `usbd`).
- `lsusb` (`user/bin/lsusb.c`, from `k36_kinfo(K36_KINFO_USB / K36_KINFO_USB_DESC)`): one line
  per root hub and device (port path, speed, IDs, class, bound driver), `-t` tree, `-v`
  decoded descriptors, `-s` resource counters (`dma_pages devices usbd slots`) for tests.

## 8. Not supported
- **Isochronous transfers** (audio, webcams): their endpoints are left out; such devices are
  enumerated and listed only. No USB streams, so no **UAS** (USB Attached SCSI: sticks and
  disks that offer both UAS and Bulk-Only are used through Bulk-Only; UAS-only devices are
  not usable).
- **EHCI, UHCI, OHCI** controllers (USB 2.0/1.1 controllers of older machines): only
  reported in the log. A machine whose USB ports are not on an xHCI controller has no USB
  here (most machines since about 2012 route all their ports to xHCI).
- Mice and tablets (left alone), other HID devices, serial adapters, network adapters, audio,
  card readers' extra LUNs (LUN 0 only), alternate settings (setting 0 only, except
  multi-TT hubs), USB 3 link power management, selective suspend, more than one
  configuration (the first is used), keyboard layouts other than US.
- No restart of a controller that failed (its devices are removed, the rest of the kernel
  carries on).

## 9. Tests (`kernel/tests/usb/`)
`kernel/tests/usb/run.sh [test ...]` (or `python3 kernel/tests/usb/run_usb_tests.py O [test
...] [--loops N]`) boots QEMU once per test and drives it through the serial console and
the QEMU monitor (`sendkey` types on the USB keyboard, `device_add`/`device_del` plug and
unplug); one PASS/FAIL line per test.

| Test | What it checks |
|---|---|
| `utm_keyboard`, `utm_keyboard_qemu` | no PS/2 controller (`i8042=off`), NEC (UTM, 1033:0194) / QEMU xHCI, USB keyboard + tablet: log in by typing, every key class (letters, digits, symbols, Shift, Caps Lock, Backspace, arrows, Home/End, Delete, history, F-keys, keypad with and without Num Lock, Ctrl+C/U/D), typematic repeat, `lsusb` |
| `ps2_same_keys`, `key_bytes` | the same key session on the PS/2 keyboard; 43 key presses typed into `hexdump -C` on a USB keyboard and on the PS/2 keyboard give byte-for-byte the same (and the expected) 64 bytes |
| `ps2_and_usb` | PS/2 and USB keyboard together, USB keyboard unplugged (PS/2 still types), two USB keyboards plugged in |
| `report_protocol` | report-descriptor parsing (`usbkbd=report`) |
| `storage_k36fs_usb3`, `storage_fat_usb2`, `storage_cross` | K36FS and FAT32 sticks on USB 3 and USB 2 ports (all four combinations, two sticks at once): read, write, `cmp`, then the image checked on the host (`k36fs-debug`, `mtools`, `fsck`) |
| `storage_4k` | 4096-byte logical blocks |
| `storage_big` | 3 TiB stick: READ CAPACITY(16), READ/WRITE(16) on a partition beyond 2 TiB |
| `root_on_usb` | UTM configuration with the root file system on a GPT stick as the only disk |
| `hubs` | two hubs deep with a keyboard, a stick and a mouse; the outer hub unplugged with everything behind it, plugged in again |
| `misc_devices` | mouse, tablet, audio, serial, network, smart-card devices listed and left alone |
| `errors` | injected read and write errors: sense data, `-EIO` to the program, stick usable afterwards |
| `timeout` | a READ held for 30 s (QEMU I/O throttling): timeout, Stop Endpoint, reset recovery, retry |
| `usb_off`, `no_controller`, `kernel_shell` | `usb=off`; no controller (silent); kernel shell with a polled USB keyboard |
| `irq_modes` | MSI-X, MSI, INTx (ACPI `_PRT`), INTx without ACPI (falls back to polling), forced polling, on both controller models |
| `hotplug_loops` | 30 x keyboard, 30 x stick, 30 x hub+keyboard plug/unplug; a stick pulled during a read and (behind a hub) during a write; DMA pages, device structs, slots and kernel memory back at the baseline, fsck clean |

QEMU limits what can be tested: its hub is full-speed only (no transaction translators, no
high-speed or USB 3 hubs), its keyboard and stick are high/super speed (no low-speed
device), there are no isochronous transfers, no BIOS handoff (OVMF does not use the
controller) and no scratchpad buffers.

## 10. Real hardware: untested, and what to look for
Nothing here has run on a real machine. Written conservatively (every wait bounded,
specification delays honoured: 100 ms connect debounce, port-reset completion polled, 10 ms
reset recovery, 2 ms set-address recovery, 100 ms+ hub power-on wait, BIOS handoff bounded at
1 s), but these paths have never executed:
- the **BIOS handoff** (if the firmware does not let go the log says so; boot with
  `usb=off` if the machine misbehaves afterwards), the Intel PCH EHCI-to-xHCI **port
  switch**, **scratchpad buffers**, 32-bit-only DMA (`AC64 = 0`), 64-byte contexts,
  xHCI 0.96 controllers;
- **high-speed and USB 3 hubs**, transaction translators (low/full-speed devices behind a
  high-speed hub, every real external hub and many laptops' internal ones), multi-TT, hubs
  more than two deep, USB 3 link training problems (warm reset), **low-speed** keyboards;
- real keyboards' report descriptors (only QEMU's was parsed), keyboards with several HID
  interfaces, keyboards that stall `SET_IDLE`/`SET_REPORT`;
- real sticks' quirks (Linux has hundreds: sticks that hang on `MODE SENSE`, lie about their
  capacity or need long spin-up), card readers, write-protect switches, sticks slower than
  the 20 s data timeout;
- controller failure handling (HSE/HCE), interrupt storms on shared INTx lines,
  `Configure Endpoint` bandwidth errors (the device is then not usable at all, even for
  listing).
Useful when something goes wrong: `usb=debug` (every failed request with its completion
code), `usb=poll` (rules out interrupt routing), `lsusb -v`, and the boot log lines starting
with `xhci:` and `usb `.
