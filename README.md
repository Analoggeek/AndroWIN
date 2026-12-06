# vmmon

A minimal x86-64 virtual machine monitor (VMM) on Linux/KVM, written in C.
Long-term goal: boot Windows 11. Everything is built in small, testable
milestones — one milestone per commit, acceptance test first.

## Status

| Milestone | Scope                                            | State |
|-----------|--------------------------------------------------|-------|
| 0         | Project skeleton, Makefile, CLI scaffolding      | done |
| 1         | VM + vCPU + RAM, real-mode entry, COM1 output | done |
| 2         | 1 MiB RAM, guest-driven real→32-bit protected mode switch | done |
| 3         | 32-bit world: IDT + #UD/#GP handling, debug port 0xE9 | done |
| 4         | Long mode: PML4/PDPT/PD identity map, EFER.LME, 64-bit entry | done |
| 5         | E820 handoff at 0x5000, 16-byte IDT gates, #UD in 64-bit | done |
| 6         | Boot loader: MBR image, signature check, payload above 1 MiB | done |
| 7         | Storage: PCI bus, virtio-blk, MBR disk driver      | done |
| 8         | Input: virtio-keyboard, events into guest memory   | done |
| 9         | Real UART: 16550 on COM1, polled guest drivers     | done |
| 10        | Boot a real Linux bzImage with no firmware         | done |
| 11        | Initramfs with a static busybox shell              | done |
| 12        | UEFI (OVMF): pflash, fw_cfg, irqchip, PCI, AHCI boot disk | in progress |
| 13        | TPM 2.0                                            | planned |
| 14        | Windows 11 boot bring-up                           | planned |

## Layout

```
include/     public headers (kvm.h, devices.h, serial.h, log.h, vmmon.h,
             linuxboot.h -- the boot protocol structs, no kernel tree needed)
src/         main.c (CLI), log.c, kvm.c (all KVM ioctls live here),
             linuxboot.c (bzImage parsing + the zero page)
src/devices/ emulated hardware, one file per device
tests/       acceptance tests (run_tests.sh) and offline unit tests
             (linuxboot_test.c -- runs with no KVM and no kernel)
build/       out-of-tree output (git-ignored)
```

Rules the code follows:

* **Only `src/kvm.c` includes `<linux/kvm.h>`.** Everything else sees opaque
  handles, so KVM version differences are contained in one file.
* **Devices talk to the VMM through `struct device_ops`** — adding hardware
  never touches the main loop.
* **Warnings are errors** (`-Werror`), and every ioctl failure carries a
  readable message via `kvm_last_error()`.

## Milestones 1-9: what the run actually looks like

```sh
make                                        # vmmon + both guest payloads
./build/vmmon -g build/guest/hello.bin
Hello
serial: divisor latch reads back
./build/vmmon -g build/guest/serial16.bin
serial16: 16-bit polled output
serial16: 32-bit polled output
serial16: registers read back
./build/vmmon -b 9600 -g build/guest/hello.bin   # same bytes, later
Hello
serial: divisor latch reads back
./build/vmmon -g build/guest/pm.bin
Hello from 32-bit protected mode
./build/vmmon -g build/guest/lm.bin
Hello from 64-bit long mode
./build/vmmon -g build/guest/idt.bin
#UD caught
#GP caught
done
./build/vmmon -g build/guest/e820.bin
e820: map ok (3 entries)
#UD in 64-bit
done
./build/vmmon -d build/guest/boot.img -k am
boot: read sector 0 from disk
boot: disk signature ok
boot: payload found on disk
boot: payload running
boot: image GPA 0x100000 matches bootinfo
boot: staged MBR signature is 0xAA55
boot: keyboard found at 0xFE004000 (1af4:1041)
boot: key events from the device
boot: key code 0x001e down
boot: key code 0x001e up
boot: done
./build/vmmon -vv -g build/guest/pm.bin     # + one line per KVM exit
```

Real mode (`hello.bin`) and the real-to-protected-mode transition (`pm.bin`)
are both guest-driven: the VMM only supplies reset state and RAM.

`idt.bin` installs an IDT with handlers for #UD and #GP, deliberately triggers
both faults, and keeps running -- while `crash.bin` (same payload, no IDT) must
triple-fault. That pair is the regression test for exception handling.

`lm.bin` builds its own page tables (PML4/PDPT/PD at 0x8000/0x9000/0xA000), sets
CR4.PAE, writes EFER.LME, enables paging and far-jumps into a 64-bit code
segment. RAM is 2 MiB so the guest's 2 MiB identity page is fully backed.

`e820.bin` covers the handoff every kernel needs before it can manage memory.
Before the vCPU starts, the VMM writes a small boot-info block at a fixed guest
physical address (GPA 0x5000): a header with the E820 entry count and version,
then byte-packed 24-byte entries. The layout is a subset of the classic BIOS
E820 map -- the format bootloaders already hand to kernels -- so it costs almost
nothing to describe and nothing to explain:

| Entry | Base       | Length     | Type | Meaning |
|-------|------------|------------|------|---------|
| 0     | 0x0        | 0x9FC00    | 1    | usable low RAM, ends below the EBDA |
| 1     | 0xA0000    | 0x60000    | 2    | VGA/BIOS hole, reserved on purpose |
| 2     | 0x100000   | 0x100000   | 1    | usable high RAM (up to our 2 MiB) |

Usable total is 1663 KiB. The 0xA0000-0xFFFFF window is advertised as reserved
even though our RAM is one contiguous block: VGA and VGA BIOS live there on real
hardware, and a guest that trusts the map must avoid it. Paying 384 KiB for that
compatibility is the right trade.

The guest validates the map (count, first entry, no range crossing 2 MiB, some
usable memory), installs a 64-bit IDT with 16-byte gates, and executes `UD2`.
Because CS.L is set, the CPU selects the 64-byte gate layout, where the handler
offset is split across bits 15:0, 31:16 and 63:32 and an IST index sits in the
middle -- the layout is the reason a 32-bit IDT silently does not work here.
The handler prints and jumps to the continuation instead of `iret`-ing, because
the payload is proving delivery, not building a full exception frame.

When KVM itself reports an intercepted fault to userspace, the VMM decodes the
guest's IDT for the log (`guest exception 6 (#UD undefined)` followed by
`IDT[6] ... type=0xe`). In normal long-mode operation KVM injects the fault into
the guest without telling us, so that half of the check is exercised through the
shim's `FAKEKVM_INTERCEPT_FAULTS=1` mode and labelled as such in the test output.

`boot.img` is a real boot image instead of a test blob, and `-d` boots it:
512-byte MBR at the front, payload behind it, entered the way a BIOS enters a
boot sector (`CS:IP = 0000:7C00`, `AX = 0xAA55`, `EBX` = image GPA). The VMM
validates the image on the host side (size, `0x55AA` at offset 510) because a
corrupt image should fail with a message, not by executing random bytes.

The payload is not at 0x7C00. That is what makes this a boot loader and not just
another stub: the MBR checks a `PAY1` magic at image offset 512 and jumps past
it, so the payload runs from a memory region the loader had to set up. In
milestone 6 the VMM still staged the whole image in RAM at 0x100000 and
described that window as E820 *reserved*; milestone 7 replaces the staging with
a disk read (below), while the staged copy stays as the payload's reference for
the `boot_image_gpa` handoff.

Two build notes worth knowing, both found the hard way:

* The MBR and the payload are assembled **separately**, at 0x7C00 and at the
  payload's own load address, then concatenated. One flat binary at 0x7C00 gets
  every absolute address in the payload wrong.
* Only 512 bytes are in memory at 0x7C00, so the MBR's GDT lives inside the
  first sector and the MBR must switch to protected mode before it can address
  anything above 0x10FFEF -- the highest physical address a real-mode segment
  base can reach.

### Milestone 7: the disk is a device, not a copy

The payload no longer arrives by being staged. Sector 1 is read off a virtio-blk
device by a driver that lives in the 512-byte MBR:

1. **PCI.** Config mechanism #1 on 0xCF8/0xCFC: the MBR scans bus 0 slots 0..31
   for vendor `0x1AF4` / device `0x1042`. An empty slot reads all ones, so a
   missing disk is one compare, not a timeout. The host bridge implements BAR
   sizing (write all ones, read the mask back) and the `PCI_COMMAND` memory-space
   bit; a device whose BAR was never assigned answers nothing.
2. **virtio 1.0.** BAR0 holds the common-config page (0x00), the notify page
   (0x1000) and the device config (0x2000, capacity at +0x00). The MBR publishes
   the descriptor table, then the avail and used rings, enables queue 0, and
   reads `capacity` to know the disk has two sectors.
3. **Requests.** An avail ring entry points at a three-descriptor chain:
   a 16-byte request header (type/read, LBA), a 512-byte data buffer, and a
   status byte the device writes back. A write to the notify page is an MMIO
   exit that makes the device walk the chain and fill the used ring; the guest
   polls `used.idx`, because this VMM has no interrupt routing yet.
4. **The read is the proof.** Sector 0 comes back with `0xAA55` at +510 -- the
   same signature the VMM checks on the host side -- and sector 1 with `PAY1`.
   Only then does the MBR jump to the payload, and `DRIVER_OK` is written after
   both reads, because the spec allows a device to use a queue the moment it is
   enabled.

The whole driver is 512 bytes because nothing is copied and nothing is cleared:
the descriptor table, the request header and the status byte live at fixed
offsets inside the boot sector itself (it is RAM once loaded), and both rings sit
in high RAM nothing has written, so they are zero without a single store. The
device treats a bad chain (wrong length, a write-descriptor where a read belongs,
a NEXT flag that loops) as a guest bug: it logs and fails the request instead of
reading memory the guest did not offer.

The `0xFE000000` BAR is deliberately outside the 2 MiB RAM region, so every BAR
access is a genuine `KVM_EXIT_MMIO` the host must decode -- a shared memory
window would make the "device" a pointer dereference.

### Milestone 8: the keyboard pushes events into the guest

Every device so far has been request/response: the guest hands over a buffer and
the device fills it because the guest asked. An input device inverts that. The
driver queues empty buffers and gets on with its life; the device fills them
when a key is pressed, possibly much later. Milestone 8 adds that second virtio
function and, with it, the guest-ward direction:

1. **A second function, discovered not assumed.** Slot 5 advertises
   `1af4:1041`, class `09:00` (input/keyboard). The payload runs the same PCI
   handshake the MBR runs for the disk -- size BAR0, assign `0xFE004000`, turn
   on memory space -- which is the point: nothing about the second device is a
   special case in either the guest or the host bridge.
2. **Device config is a real region.** `virtio_input_config` is
   `select`/`subsel`/`size` at 0x00..0x02, five reserved bytes, then a data
   window at **0x08**. The guest selects `VIRTIO_INPUT_CFG_ID`, reads the 16-byte
   ID block out of that window and checks bustype 3 (USB) and vendor `0x1AF4`.
   Both fields are served one byte at a time by the device and assembled at
   whatever width the guest reads, so a 16-bit read and two 8-bit reads return
   the same value -- which is what the spec says and what drivers actually do.
3. **Events flow guest-ward.** Four descriptors of one 8-byte
   `virtio_input_event` each (`u16 type`, `u16 code`, `u32 value`). One keypress
   is four events -- press, `SYN_REPORT`, release, `SYN_REPORT` -- so the device
   fills exactly one buffer per chain and keeps the rest of the sequence in a
   FIFO until the driver offers the next buffer. The guest rings the doorbell
   once per poll and prints the code and the value it found in its own memory:
   `0x001e` is `KEY_A`, first with value 1, then 0.
4. **A device with nothing to say says nothing.** When no key is pending the
   device returns `VIRTIO_CHAIN_RETAIN` and the transport leaves the chain
   untouched: no used-ring entry, no `last_avail` advance. Completing the buffers
   empty instead would be indistinguishable, to the driver, from four events that
   all read zero -- and a test that cannot tell "no key" from "key code 0" is
   not testing anything. The negative control in `make test` boots the same
   image with no `-k` and requires `boot: keyboard sent no events`.

`-k/--keys` is the host side: each character becomes one keypress (press, SYN,
release, SYN) fed to the device before the vCPU starts, so the payload's poll loop
has something to find. `a`, `d`, `m`, `x` and Enter are mapped; a character the
map does not know is refused with a message rather than silently dropped.

### Milestone 9: a real UART, and a driver that treats it as one

Until now `out 0x3F8` printed a byte, because a device answered the port and the
VMM wrote the result to stdout. That is a byte sink, not a serial port: it never
says no. Milestone 9 replaces it with a 16550 model on `0x3F8`-`0x3FF` and
rewrites the guest as the kind of driver every bootloader has:

1. **Registers.** THR/RBR (0), IER (1), IIR/FCR (2), LCR (3), MCR (4), LSR (5),
   MSR (6), SCR (7) -- plus DLL/DLM at 0 and 1 while LCR.DLAB is set. The MCR and
   IER bits are latched and read back, the scratch register round-trips, and IIR
   reports the FIFO-enable bits from FCR, so a driver that checks what it wrote
   finds it there.
2. **LSR tells the truth.** `THRE` (0x20) is set whenever the transmitter can
   accept a byte; `TEMT` (0x40) only when the shift register is empty too. By
   default there is no throttle and a byte is complete the moment it is written.
   With `-b/--baud RATE` the device opens a real transmit window of
   `10e9/RATE` ns per byte using the guest clock, `THRE` stays clear while it is
   open, `TEMT` clears as soon as a byte is pending, and a `TEMT` poll blocks
   until the line is genuinely idle.
3. **The guest polls.** `hello.asm` programs 8N1 and a divisor, then for every
   byte polls `LSR.THRE`, writes `THR`, and at the end waits for `LSR.TEMT` so the
   last byte has shifted out before the `HLT`. It then re-reads the divisor
   through the DLAB window and prints `serial: divisor latch reads back` only if
   the latch, not the console, received it. Against a device that ignored DLAB
   that line would be `serial: divisor latch clobbered`.
4. **A second guest proves it is a device.** `serial16.bin` is written
   separately: it programs divisor 2, prints a line from 16-bit real mode, checks
   LCR/MCR/IIR/SCR readbacks, then switches to 32-bit protected mode and prints
   two more lines with the same polled sequence. Same device, different binary,
   both code models.

Why the poll matters: the throttled run is the test that cannot be faked. At
9600 baud a byte takes ~1.04 ms, so a driver that skips the `THRE` check loses
characters and the output changes; the suite requires the same bytes and at
least one `LSR` read per byte transmitted. The unthrottled run is what makes
the default fast.

One host-side bug this milestone had to fix first: `handle_pio()` offered every
port access to every device and the *last* device that answered won, so
`debugport` and the PCI host bridge were overwriting the UART's answers. Devices
now declare a port window (`pio_base`, `pio_count`) in `struct device_ops`, and
the dispatcher only offers an access to devices whose window covers it.

Guests can also use the debug port (0xE9): bytes written there appear in the
host log as `dbgport: ...`, independent of the serial console.

### Milestone 10: a real kernel, and no firmware at all

Everything up to here booted a payload we wrote. Milestone 10 boots Linux:
`-K bzImage` loads a real kernel and enters it with the x86 boot protocol, with
no BIOS, no UEFI and no option ROMs in between.

The protocol is the whole job, and it is small enough to state: a bzImage is a
real-mode `setup` stub followed by the compressed kernel, and the stub's header
at file offset `0x1f1` says where everything goes. Since protocol 2.12 a 64-bit
loader is allowed to skip the stub entirely -- load the protected-mode payload
itself, build `struct boot_params` ("the zero page") by hand, and jump to
`load_address + 0x200` **in long mode** with `%rsi` pointing at the zero page.

1. **Parse the header** (`linux_kernel_parse`). Magic, protocol >= 2.00,
   `LOAD_HIGH` (a zImage needs the stub), and `XLF_KERNEL_64` (we only enter
   64-bit). `syssize` is in 16-byte paragraphs; `setup_sects == 0` means 4.
2. **Load address.** `pref_address` is not a hint -- it is the address the image
   was linked for, so it wins even for a non-relocatable kernel. Without one,
   `0x100000`. The kernel is copied there *before* the vCPU exists, because
   nothing may write to it afterwards.
3. **Build the zero page** (`linux_build_boot_params`). Start from a
   `calloc`'d 4 KiB buffer, copy the setup header in, then fill the fields the
   kernel actually reads: `type_of_loader = 0xff` (an honest "unknown loader"),
   `loadflags = LOAD_HIGH`, `code32_start`, `cmd_line_ptr`, the E820 table and
   `screen_info`. `sentinel` stays zero -- it is a broken-loader detector, and a
   non-zero value makes the kernel discard most of what we wrote.
4. **The E820 map** (`linux_build_e820`). Low RAM to `0x9FC00`, the EBDA and the
   VGA hole reserved, then RAM above 1 MiB *minus* the ranges this loader owns
   (the zero page, the command line, the page tables). Those ranges are removed,
   not marked reserved: reserved memory may be reused by the kernel, and our
   command line is not something it may reuse.
5. **Long mode** (`vm_setup_long_mode`). A GDT with `__BOOT_CS` (0x10, L=1,
   execute/read) and `__BOOT_DS` (0x18, read/write), both 4 GiB flat; unused
   selectors marked unusable rather than merely empty, because KVM rejects a
   present descriptor with selector 0. Then `CR3`, `CR4.PAE`, `CR0.PG` and
   `EFER.LME` -- and in that order, since `PG` alone gives a 32-bit page walk and
   `LME` alone does nothing. Interrupts are disabled and `%rsi` carries
   `boot_params`.
6. **The interrupt controller is KVM's.** `KVM_CREATE_IRQCHIP` gives the guest a
   PIC, an IOAPIC and a local APIC; `KVM_CREATE_PIT2` gives it the 8254. None of
   that is modelled here, and that is the point: a hand-written PIC would be a
   third source of interrupt state to debug against a kernel that reconfigures
   everything anyway.

Two things are easy to get wrong and both fail as a triple fault with no
message:

* **The identity map must cover more than RAM.** Linux probes the LAPIC at
  `0xFEE00000` and the IOAPIC at `0xFEC00000` before it has its own tables, and
  an unmapped guest-physical address is a machine check. The PD is filled with
  all 512 entries -- 1 GiB of coverage -- and reads outside a KVM memory slot
  return all-ones, which is what firmware returns for "no device".
* **CPUID must not promise more than the tables cover.** 512 x 2 MiB is 1 GiB,
  so `0x80000008` reports a 32-bit physical address width. Tell a kernel it has
  40 bits and it will happily use an address the tables do not describe.

The expected end of this milestone is a **panic**, not a prompt: with no
initrd there is no root filesystem to mount, and the kernel says so on the
serial console after printing its version banner. `panic=-1` in the default
command line keeps the guest parked at the panic so the log stays readable
instead of rebooting in a loop.

`tests/linuxboot_test.c` checks all of the above offline -- header decoding,
E820 arithmetic and every zero-page offset -- against a synthetic bzImage, so a
typo in a pad size is caught by `make test` instead of by a kernel that hangs
before its first line. `VMMON_KERNEL=/path/to/bzImage make test` adds the
handoff assertions against a real kernel.

### Milestone 11: an initramfs, and a shell to type into

Milestone 10 ended in a panic because there was no root filesystem. The fix is
not a disk: it is a **ramdisk the kernel unpacks into RAM before it mounts
anything**, which is what every distribution's boot actually starts with.

`make initramfs` builds `build/initramfs.cpio.gz` from `guest/initramfs/` and a
static busybox:

```
/init                  the program the kernel executes first
/bin/busybox           static; no loader, no libc, no modules in the image
/bin/{sh ls cat ...}   applet symlinks -- busybox only resolves a name if the
                       symlink exists
/proc /sys /dev        empty directories, mounted by /init
```

The whole image is ~750 KiB compressed, and there is a reason it is that small:
the kernel has to unpack it into RAM *before* it can ask for anything, so the
ramdisk competes with the kernel for memory. A dynamically linked busybox would
drag the host's `/lib` in with it and the image would be several megabytes.

`/init` has one job beyond printing a banner: hand the console to a shell with a
controlling terminal. That means `/dev/console` has to exist, which means
`devtmpfs` has to be mountable, which is why the script mounts `/dev` and says
so out loud when it cannot. An `/init` that fails here still exits 0 and the
boot looks fine until the point where you type at a prompt that never arrives.

**Placement.** The ramdisk goes *above* the kernel, at
`load_addr + init_size` rounded up to a page -- not in the 640 KiB hole below
1 MiB, which only fits a tiny ramdisk once the zero page and page tables are in
it. And it is removed from the E820 map, not marked reserved: reserved memory
may be reused by the kernel, and a ramdisk the kernel allocates over is a
ramdisk that gets overwritten by the first `kmalloc`. `linux_initrd_place()`
returns a failure rather than a bad address when the ramdisk cannot fit, which
is the difference between a message and a silent corruption.

`-i/--initrd` is the flag. Without it the boot behaves exactly as milestone 10
did -- no ramdisk, no shell, a panic about the missing rootfs.

**What the test checks without a kernel**: that the image is a *newc* cpio (the
kernel silently ignores the old binary format, which looks identical to "the
kernel had no initramfs"), that `/init` is present and executable and really
does `exec /bin/sh`, and that the initrd range is absent from the usable E820
ranges. **With** a kernel it checks the part that cannot be faked: the banner
appears, the kernel reports unpacking the initramfs, `/init` runs, a command
echoes back, and the kernel did not print "No working init found".

`make test` runs the acceptance suite. On a host **without** `/dev/kvm` the
run-loop checks fall back to `tests/fakekvm.c`, an `LD_PRELOAD` shim that
implements the KVM ioctls we use plus a tiny interpreter for the guest payload.
Those results are labelled `FAKE KVM shim` -- they prove the VMM side is wired
correctly, not that hardware works.

## Build & test

```sh
make                    # -> build/vmmon
make test               # milestone acceptance tests
make initramfs          # -> build/initramfs.cpio.gz (needs a static busybox)
make linuxboot-test     # the M10 protocol checks alone (seconds, no KVM)
make check-kvm          # verify /dev/kvm accessibility (exit 3 = no device)
./build/vmmon --help

# Boot a real kernel. Needs /dev/kvm; expect a panic about the missing rootfs.
./build/vmmon -K /boot/vmlinuz-$(uname -r) -m 512 -vv

# Boot it into a shell instead: initramfs with a static busybox.
make initramfs
./build/vmmon -K /boot/vmlinuz-$(uname -r) -i build/initramfs.cpio.gz -m 512 -vv

# Same, but let the suite assert the handoff against that kernel too.
VMMON_KERNEL=/boot/vmlinuz-$(uname -r) make test
```

## Host requirements (Ubuntu / Debian)

```sh
sudo apt update
sudo apt install -y build-essential gcc make git \
                    linux-headers-$(uname -r) \
                    qemu-utils ovmf

# hardware virtualization must be enabled in firmware
egrep -c '(vmx|svm)' /proc/cpuinfo        # must be > 0
sudo modprobe kvm_intel                   # or kvm_amd
ls -l /dev/kvm
sudo usermod -aG kvm "$USER"              # then re-login
```

`/dev/kvm` inside a container requires `--device /dev/kvm`. VMs inside VMs
(nested virtualization) can be slow or unavailable.
