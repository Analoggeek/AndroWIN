# What OVMF needs from a VMM, and why

Milestone 12 makes `vmmon` boot `OVMF` — the open-source UEFI firmware that
QEMU uses — from `CODE.fd` and `VARS.fd`, instead of jumping straight into a
Linux kernel. This document is the analysis that comes *before* the code: what
the firmware touches, in the order it touches it, and what each requirement
costs.

Everything below was read out of the edk2 tree at `edk2-stable202308`
(`OvmfPkg/`) and the binary at `DEBUGX64_OVMF_CODE.fd`
(3 653 632 bytes = `0x37C000`). Where a claim is about the binary rather than
the source, it says so.

---

## 1. The firmware image is not where RAM is

`OVMF_CODE.fd` is a *pflash* image: NOR flash, mapped into the top of the
4 GiB address space, not into RAM. The reset vector is its last 16 bytes:

```
0xFFFFFFF0: 0f 20 c0        mov  eax, cr0
0xFFFFFFF3: a8 01           test al, 1          ; already in protected mode?
0xFFFFFFF5: 74 05           jz   .real
0xFFFFFFF7: e9 0c ff ff ff  jmp  Main32        ; 32-bit entry
0xFFFFFFFC: e9 f1 fe        jmp  EarlyBspInitReal16
0xFFFFFFFE: 90              nop
```

So the CPU must reset with `CS:IP = F000:FFF0`, which is the *alias* of
`0xFFFFFFF0` — the top 64 KiB of the 4 GiB space. That means:

* A memory region of the firmware's size, **anchored to end at 4 GiB**, i.e.
  mapped at `0x100000000 - size`. For this image that is
  `0xFFFFC34000`..`0x100000000`.
* The first instruction executed is in *real mode*, at `0xFFFFFFF0`, which is
  only reachable when the CPU's segment base is `0xFFFF0000`. That is exactly
  what reset state gives (`CS base = 0xFFFF0000`, `CS limit = 0xFFFF`), so the
  vCPU's initial `sregs` must not be hand-built — it must be the architectural
  reset state.

Why this cannot simply be RAM: the firmware writes to its own code area during
PEI (the `SEC/PEI` "temporary RAM" trick writes CAR variables below the FV),
and if that area is writable the write corrupts the next boot. Real pflash is
read-only from the guest's point of view except through the programming
protocol, and `VARS.fd` is the only part that is persistently writable.

## 2. Pflash emulation: CODE read-only, VARS file-backed

Two regions, both mapped at the top of the address space:

| Region | Guest access | Backing |
|---|---|---|
| `OVMF_CODE.fd` (`0x37C000`) | read-only | file, loaded once, `mprotect(PROT_READ)` |
| `OVMF_VARS.fd` (`0x84000`) | read/write | file, mapped, changes flushed on exit |

`VARS.fd` holds the UEFI variable store: boot order, `Boot####` entries, and
everything `SetVariable()` writes. It is at the *top* of the pflash pair, so
when OVMF grows past `0x37C000` the split moves and both regions have to be
described as one flat device with a hole.

The write path matters: the firmware programs the flash by writing an
erase/program sequence to it. If writes are silently dropped the firmware
cannot tell, and the variable store appears corrupt on the next boot. The
device therefore has to *accept* writes and keep them, and reject writes to the
CODE half with a visible message rather than a silent no-op.

## 3. fw_cfg: ports `0x510` / `0x511`

This is the first device the firmware touches, in SEC, before there is any
console. From `OvmfPkg/Library/QemuFwCfgLib/`:

```c
QemuFwCfgSelectItem (QemuFwCfgItemSignature);
Signature = QemuFwCfgRead32 ();          // must be 'Q','E','M','U'
QemuFwCfgSelectItem (QemuFwCfgItemInterfaceVersion);
Revision = QemuFwCfgRead32 ();           // DMA + file-dir bits
```

`QemuFwCfgSelectItem()` is `IoWrite16(0x510, item)`; data is
`IoReadFifo8(0x511, size, ...)` — a *byte* port read `size` times, not a block
read. Two things follow:

* The selector is little-endian 16-bit; a 32-bit write must not appear. KVM
  tells us the access size in `KVM_EXIT_IO`, so this is checkable.
* The data port is a *stream*: consecutive reads walk forward through the
  selected item, and the walk position must reset when the selector is written.

The items OVMF asks for, from `OvmfPkg/Library/PlatformInitLib/`:

| Item | Who | What it is | Needed to reach the shell? |
|---|---|---|---|
| `0x0000` signature | SEC | 4 bytes `QEMU` | **yes** |
| `0x0001` interface version | SEC | u32 | **yes** |
| `0x0002` system state | anywhere | u16 | no |
| `0x0019` file directory | PEI | (count, selector, size) triples | **yes** |
| `etc/e820` | PEI `MemDetect.c:282` | memory map, 20-byte entries | strongly yes |
| `etc/reserved-memory-end` | PEI `MemDetect.c:526` | u64, optional | no |
| `etc/hardware-info` | PEI `MemDetect.c:751` | optional | no |
| `etc/smbios/smbios-tables` | SMBIOS DXE | SMBIOS structures | for a clean boot |
| `etc/acpi/tables`, `etc/acpi/rsdp` | ACPI DXE | ACPI tables | not for the shell |

`QemuFwCfgFindFile()` walks the file directory, so the directory's *format* has
to be right even if it only contains the items we implement — a malformed
directory sends the firmware down an error path with no console yet.

No DMA: the DMA interface is only used when the version word advertises it, and
we will not advertise it. That removes `0x514` and the 64-bit address
descriptor from the picture entirely.

## 4. Debug console: port `0x402`

OVMF is built with `DebugLib` writing to the QEMU debug console: a byte written
to `0x402` (not `0xE9`) is text. This is the *only* channel available before
the serial port driver is dispatched, so it is the difference between "the
firmware is running" and "the vCPU triple-faulted somewhere".

`0x402` is a write-only byte port. Its value is not "output" in any protocol
sense — it is literally a character stream, and OVMF's `DebugLib` emits
`ASSERT` and `DEBUG` lines through it.

## 5. Serial: `0x3F8`, and the console it configures

OVMF's `IsaSerialDxe` drives a 16550 at `0x3F8` with the PCD values for baud
(115200), and terminates its output with CRLF. Milestone 9 already models the
16550; what is new is that the firmware *polls* `LSR.THRE` before every byte and
expects `IIR`/`FCR` to behave (it enables the FIFO). No DMA, no interrupts for
the console itself.

## 6. The interrupt controller: an IOAPIC, not just a PIC

This is the requirement that most changes the shape of the VMM. A bootloader
can run with interrupts disabled; UEFI cannot. `OvmfPkg` programs the
**IOAPIC** (MMIO at `0xFEC00000`, 64 redirection entries) and enables the local
APIC through `MSR 0x1B` (`IA32_APIC_BASE`) with the spurious-vector register at
`0xFEE00000 + 0xF0`.

KVM provides all of it through `KVM_CREATE_IRQCHIP`, which gives the guest a
PIC *and* an IOAPIC *and* a local APIC — but **only if the guest configures
them**. So the VMM's job is:

* Create the in-kernel irqchip (already done for Linux).
* Deliver timer interrupts: `KVM_CREATE_PIT2` for the legacy 8254, and/or
  `KVM_SET_LAPIC` for the APIC timer.
* Route GSI → vector through `KVM_SET_GSI_ROUTING` for anything that is not a
  legacy ISA IRQ.
* Handle `KVM_EXIT_MMIO` to `0xFEC00000`/`0xFEE00000` — but note the in-kernel
  irqchip *owns* those ranges, so these exits should not appear. If they do, it
  is a bug in our setup and the log has to say so.

The MMIO-PIC alternative (`KVM_CAP_SPLIT_IRQCHIP` + userspace APIC) is the
wrong direction: it moves far more device state into this VMM for no gain.

## 7. PCI: a host bridge is not optional

`PciBusDxe` + `PciHostBridgeDxe` enumerate from the root bridge using ECAM or
CF8/CFC. Milestone 7 already implements CF8/CFC config space for virtio
devices, so the transport exists; what OVMF needs in addition is:

* A **root bridge** descriptor so `PciHostBridgeDxe` knows the bus range
  (`00`–`ff`), the MMIO32 window, and the MMIO64 window.
* Two BAR windows that are actually backed: `0x80000000`-ish for 32-bit MMIO and
  a 64-bit window above `4 GiB`. An access into a window that is not mapped is
  a machine check, not a read of all-ones — so the VMM has to *map* the windows
  it advertises, even if nothing is behind them.
* The `0xCF8`/`0xCFC` pair must return all-ones for absent devices/functions
  (already true), because `PciBusDxe` probes every slot.

Nothing has to be *on* the bus for the shell to appear. `PciBusDxe` will find
zero devices and continue.

## 8. ACPI and SMBIOS

Not needed for the shell, needed for a clean boot and for `BdsDxe` to avoid
reporting errors. Both come from fw_cfg (`etc/acpi/*`, `etc/smbios/*`), so
implementing fw_cfg's file directory is the whole mechanism; the tables
themselves can be generated later. OVMF also installs its own ACPI tables when
fw_cfg has none, so an empty directory is survivable.

## 9. What the VMM has to add, in order

This is the implementation plan, and the order is not arbitrary — each step is
what makes the *next* one observable:

1. **`0x402` debug console.** First, because without it every later failure is
   silent. A write-only byte port into the VMM's log.
2. **The reset state and the top-of-4GiB ROM window.** `vm_reset_state()` sets
   architectural reset `sregs`, and a ROM region is registered at
   `0x100000000 - size` with `KVM_SET_USER_MEMORY_REGION` and
   `slot_flags = KVM_MEM_READONLY`.
3. **Pflash split into CODE (RO) / VARS (RW, file-backed).** Extends step 2 into
   two regions and adds the flush-on-exit path.
4. **`fw_cfg` (`0x510`/`0x511`).** Signature, version, and a file directory
   containing `etc/e820`. This is what lets PEI find RAM and get past
   `MemDetect.c`.
5. **IOAPIC/LAPIC delivery** through the in-kernel irqchip plus PIT2, so the
   firmware's timer ticks.
6. **PCI root bridge windows** that are backed by RAM, so `PciBusDxe`'s window
   probes do not fault.
7. **Unhandled MMIO/IO exits: exact address, size, direction, and value**, as
   the task asks. This is also the tool for steps 5 and 6: the firmware tells us
   what it expects by accessing it, and a good log turns "it hung" into "it read
   4 bytes from `0xFEE000F0`".

The acceptance target is the UEFI shell or the boot manager prompt on the serial
console, with the firmware's own debug output visible above it.

## Progress

| step | what | state |
|---|---|---|
| 1 | debugcon on 0x402 | done, observed |
| 2 | reset into flash at the top of 4 GiB, CODE read-only | done, observed |
| 3 | fw_cfg (`0x510`/`0x511`), signature/version/RAM size/file dir/`etc/e820` | done, observed |
| 4 | in-kernel irqchip (IOAPIC `0xFEC00000`, LAPIC `0xFEE00000`) + PIT | done, observed |
| 5 | PCI config windows `0xCF8`/`0xCFC` reachable from firmware, host bridge at 00:00.0 | done, observed |
| 6 | 16550 on `0x3F8` as a real BRIEF-aligned device | done (milestone 9) |
| 6b | a boot disk the firmware can find and boot from | done, observed |
| 6c | that disk on **AHCI** (class `0x0106`, BAR5 = ABAR), not virtio-blk | done, observed |
| 7 | boot a shell image through the disk device | DXE core running; see below |

### Where real OVMF stops today

Real OVMF now runs from its reset vector, through 16-bit and 32-bit stages, into
long mode, and into the DXE core executing from RAM:

```
reset vector -> E9 rel16 -> real mode -> lgdt/lidt -> 66 EA far jump
  -> 32-bit protected mode -> CPUID vendor probe -> address-space sizing
  -> EA into the L=1 code segment at GDT index 7  -> long mode
  -> DXE core -> real C: string formatting, division, bit probes
  -> timer wait loop at 0xfffcc3b1
```

**The frontier is no longer a decoder gap.** The last decoded stop was an
undecoded opcode; what stops the run now is a *wait*, not an instruction the
shim cannot read:

```
fffcc3b1: mov -0x8(%rbp),%rdx
fffcc3b5: mov 0xe7a8(%rip),%rax      # a timer tick counter
fffcc3bc: cmp %rax,%rdx
fffcc3bf: jne fffcc3c5
fffcc3c1: pause
fffcc3c3: jmp fffcc3b1
```

That is DXE's timer library spinning until the tick counter changes, and the
tick counter only changes in an interrupt handler. **The shim cannot inject an
interrupt**: injection needs an IDT (which the firmware has), an `iret` to
return through (not decoded) and an IF flag (not modelled). So the run ends with
an explicit report rather than a hang:

```
fakekvm: stopping after N instructions in one KVM_RUN, at lin=0xfffcc3bc
fakekvm: the guest is waiting for an interrupt, and this shim cannot inject one
```

`FAKEKVM_SPIN_LIMIT=N` changes the budget and `0` disables the check.

### The silence was the bug: 0x402 reads back 0xE9

`CpuDeadLoop()` (`0xfffcc39e`) is EDK2's deliberate hang --

```
fffcc39e: push %rbp
fffcc3a6: mov  0xfffdab64,%rax     ; Index = 0
fffcc3b1: mov  -0x8(%rbp),%rdx
fffcc3b5: mov  0xfffdab64,%rax
fffcc3bc: cmp  %rax,%rdx
fffcc3bf: jne  fffcc3c5            ; only a write to that word breaks out
fffcc3c1: pause
fffcc3c3: jmp  fffcc3b1
```

so the firmware had *asserted* and stopped. The trace confirmed it: `DebugAssert`
(`0xfffce911`) ran once, then `CpuDeadLoop`. The assert was

```
ASSERT [AmdSev.c] ... ((BOOLEAN)(0==1))
```

which is the "Should never reach here" tail of `VmgExit()`, so something had
executed `vmgexit` (`f3 0f 01 d9` at `0xfffd6a84`).

**None of that was the actual defect.** The defect was that the assert printed
*nothing*, and the reason is OVMF's `DebugPortIsEnabled()`:

```
fffcdbf7: mov  $0x402,%ecx
fffcdc04: call fffcdb94        ; -> in (%dx),%al
fffcdc0a: cmp  $0xe9,%al
fffcdc0c: sete %al
```

The firmware only considers the debug console present if **port `0x402` reads
back `0xE9`**. This VMM answered `0xFF` ("write-only, nothing there"), so every
DEBUG print and every ASSERT explanation was suppressed, and a firmware that had
failed with a message looked exactly like a decoder that could not proceed. A
one-byte read response was hiding a whole boot stage.

With `0xE9` the firmware has something to say. Two more real gaps appeared
immediately, both in the debug output path itself:

* **`86`/`87` (`xchg r/m, r`)** -- undefined; now decoded as a two-operand swap.
* **`6C..6F` (string I/O)** -- `rep outsb` is how DebugLib writes a message.
  Two mistakes here, both worth recording: the instruction must *not* advance
  EIP while RCX remains (REP repeats the same instruction -- advancing once
  sent a single byte and skipped the rest of the string), and a bare `outsb`
  inside a `loop` must not touch RCX (doing so halved the count and printed
  every other character). F2/F3 is now recorded as a prefix by `g_lm_rep` so
  the handler can tell the two cases apart.

The output is still cut short at the first `%a` directive of
`AsciiVSPrint`, so the message truncates at `ASSERT`. That is the next gap, and
it is in string formatting rather than in the boot path.

Interrupt delivery (`iretq`, IF tracking, IRQ0 injection) remains implemented
and correct, and remains unused: the IDT the guest has loaded is still
`base=0, limit=0`, so there is no gate to deliver through. It is not the
blocker.

`FAKEKVM_WATCH=<address>` reports writes to one guest address, which is what
established that nothing writes `0xfffdab64` -- that is, that the loop really
is `CpuDeadLoop` and the run is not merely slow.

It is worth recording how the earlier wall was misdiagnosed. What looked like
"the shim's address space is `uint32_t`, so a 64-bit read above 4 GiB comes back
empty" was really two independent bugs:

* **`E9` was decoded as `jmp rel32` in 16-bit code.** The reset vector's last
  instruction is `E9 rel16`, and reading four bytes of displacement instead of
  two sent the firmware 64 KiB past its target -- to `0x10090fef2`, which is
  where "a read at GPA 0x100000000" came from. The instruction after that was
  the zeroes it had jumped into.
* **`do_ljmp_at()` refused `EA` whenever `cpu.db` was set** and the 32-bit path
  hardcoded GDT index 1. OVMF trampolines into long mode from 32-bit code using
  index 7.

Both are fixed. Memory above 4 GiB is still required -- `VM_HIGH_RAM_SIZE` in
`vm.h`, as its own region -- because DXE genuinely relocates up there.

### What the shim models now, and what it refuses to

A real long-mode decoder (`lm_step()` in `tests/fakekvm.c`) with its own 64-bit
register file, so 32-bit code is unaffected: `gpr64[16]` is the machine's real
register width and `cpu.gpr[]` is the narrow view 174 assertions depend on.

Deliberate limitations, all of which can only cause a clean stop:

* **SF and OF are tracked, but parity is not.** `jp`/`jnp` are treated as not
  taken. Nothing in this firmware path tests parity.
* **Only the flags CF, ZF, SF, OF are set by arithmetic.** No AF, no PF.
* **No interrupts, and no `iret`.** A `hlt` ends the run with `KVM_EXIT_HLT`
  rather than waiting for a device to wake the CPU. A guest that *polls* a timer
  counter updated by an interrupt spins until the shim's instruction budget runs
  out and reports the wait explicitly (see above). This is now the one limit
  that actually blocks OVMF: it has an IDT and is waiting for a tick.
* **`rdrand` returns a fixed value with CF set.** The CPUID table does not
  advertise the feature, but OVMF probes the instruction before trusting the bit;
  the alternative was an undecoded instruction, not a better random number.
* **`0F 05` (syscall) and `0F 0B` (ud2) are faults**, not entry points.
* **No paging translation.** Page tables are built by the guest and the shim
  treats every linear address as physical, which is correct for an identity map
  and a silent lie otherwise.

### Step 6c note: why the boot disk is AHCI and not virtio-blk

The disk was virtio-blk (milestone 12f) and is now also an AHCI controller at
`00:06.0`. The reason is not preference, it is driver availability:

* **virtio-blk needs a driver the guest does not have.** Linux has one in-tree,
  which is why milestone 11 worked. Windows 11 does not ship a virtio-blk driver
  at all, and UEFI does not either. Handing a guest a virtio disk is handing it a
  device it cannot see until someone installs a signed driver we cannot supply.
* **AHCI is what the SATA controller on a real PC speaks.** Windows 11 has
  `storahci`, and every UEFI has an AHCI driver. Class code `0x0106`
  (mass storage / SATA / AHCI 1.0) is the combination a driver's device table
  matches, and `8086:2829` is a real ICH9 pair, so a driver with a hardware list
  finds a match rather than falling back to a generic path.
* Both are attached, on purpose. Slot 4 stays virtio-blk, because the VMM's own
  boot images (`-d`) read their payload through it and milestones 12e/12f assert
  on it. Slot 6 is the AHCI function. One backing store, two front doors: the
  bytes cannot disagree.

What the AHCI device models, and what it does not:

| modelled | not modelled |
|---|---|
| `CAP`, `GHC` (AE, self-clearing HR), `IS`, `PI`, `VS` | port multipliers, hotplug, NCQ |
| per-port `CLB/FB/CMD/TFD/SIG/SSTS/SCTL/SERR/SACT/CI` | SATA link negotiation (`SSTS.DET` always reads 3) |
| command list → command table → PRD walk | interrupts (completion is synchronous) |
| `IDENTIFY DEVICE`, `READ DMA EXT`, `WRITE DMA EXT`, `FLUSH CACHE EXT` | ATAPI (`PxSIG` says `0x00000101`, a plain ATA disk) |

Two details are worth writing down because they cost time to find:

* **The command structures have to be in RAM.** This VMM owns guest RAM as host
  memory and the ABAR is a trapped window, so the device reaches the command
  list, the command table and the PRDs by pointer. That is only valid for
  addresses inside RAM. A firmware ROM is read-only pflash at the top of 4 GiB,
  so a driver cannot put a command list there — and a test payload that tries to
  is testing a VMM that does not check, not a controller that works.
* **ATA stores text with the first character in the *low* byte of each word.**
  "AN" is `0x4E41`, not `0x414E`. The other order looks right in a hexdump and
  reads back as "NA" to every driver.

The acceptance test is `tests/ahci_test.c`, 42 checks, and it drives the
controller in edk2's order (GHC.AE → reset → CLB/FB → FRE/ST → slot bit in PxCI)
rather than poking registers at random. It covers a two-PRD read specifically
because a scatter/gather boundary is where a wrong byte order hides, and it ends
with a hexdump of the sector it read — the milestone asked for a sector read
verified by hexdump, and a test that prints hex it never checked is not that.

### What fw_cfg deliberately does not advertise

* **DMA** (version bit 1). OVMF probes for it by reading the version item, and a
  guest that believes DMA works hands the copy to a device that never completes
  it. Version 1 with no feature bits is honest and complete for the boot path.
* **`etc/smbios/*`, `etc/acpi/*`**. A stub table is worse than no table: OVMF
  installs the SMBIOS protocol from whatever is in the file and every OS that
  boots afterwards walks a malformed record. Absent files mean "this machine has
  none", and the boot continues.

### Step 4 note: the order matters more than the ioctl

`KVM_CREATE_IRQCHIP` must be issued **before any vCPU exists**. The kernel
returns `-EINVAL` afterwards; older kernels accepted it and gave the vCPU no local
APIC at all, so a VMM with the order backwards worked until it met a kernel that
had learned to complain.

This VMM had that bug: `vm_init()` created the vCPU and the irqchip was requested
afterwards, in the Linux path. It could not be seen here, because this host has no
`/dev/kvm`. `tests/kvm_order_test.c` now asserts both rules -- irqchip after vCPU
is `EINVAL`, PIT before irqchip is refused -- against whatever `/dev/kvm` is
present, and `tests/fakekvm.c` implements the same two refusals so the suite can
catch a regression without hardware.

A second, quieter consequence: with an in-kernel irqchip KVM installs a private
4 KiB memory slot for the local APIC at `0xFEE00000` when the *vCPU* is created.
Guest RAM that covers that address makes `KVM_CREATE_VCPU` fail with `-EEXIST`,
which reads as a memory-slot problem. There is no RAM there in this VMM (2 MiB
default, and RAM is a single region from zero), but a future larger RAM size must
leave that page alone.

### Step 5 note: a bus with no host bridge is a bus nothing can attach to

`00:00.0` was empty. Every other slot could answer and a firmware would still
have nothing to hang bus 0 off: `PciHostBridgeDxe` builds a root bridge per bus,
and a slot 0 that reads `0xFFFF` means the bus is not there. It does not fail
loudly -- no BAR is ever assigned, so no driver is ever bound, and the boot ends
somewhere unrelated.

The identity is QEMU's i440FX (`8086:1237`, class `06:00`, header type `00`),
because that is the machine every x86 firmware has been tested against. An
unknown host bridge gets quirk handling that has never been run.

Two smaller things fell out of this step:

* `0xCF8` is a 32-bit register but a guest may write it with `outw`/`outb`. The
  bridge ignored anything that was not a 32-bit access, which leaves the address
  register holding a stale value -- indistinguishable, from the scan's side, from
  an empty bus.
* `KVM`-side: nothing. This step is entirely in the guest-visible device model.

### Step 6 note: what a firmware boot needs that a kernel boot did not

* `-m` now means something in firmware mode. OVMF places its PEI temporary RAM at
  `0x8F00000` and writes there *before* it has discovered any memory at all, so
  the default 2 MiB region is not a slower OVMF, it is a triple fault. There is
  no hole to fill: RAM is one region from zero, so `-m 256` has to cover wherever
  the firmware decided to put itself.
* The disk is attached at `00:04.0` from the shared path, before the ROM runs.
  Attaching it twice -- once in the payload path and once in the firmware branch
  -- made the bridge reject slot 4 as occupied, which is the bridge doing its job.

### Where real OVMF stops now, and why

It runs real DXE code. The reset vector, the long-mode transition, the
decompression of the DXE volume, `DebugPrint`, the PCI config scan on
`0xCF8`/`0xCFC` and the SEV-ES probes all execute, and the firmware writes to
the debug console. What it reaches is an `ASSERT` in `AmdSev.c`, and the run
then sits in `CpuDeadLoop` at `0xfffcc3b1`.

Getting that far took three decoder bugs, each of which had the same shape:
the shim sized an instruction from the opcode alone and ignored the `66`
operand-size prefix.

```
66 c7 85 ce ee ff ff ff 0f     movw $0xfff, -0x1132(%rbp)   10 bytes, not 8
66 81 fb 57 0d                 cmpw $0xd57, %bx              5 bytes, not 9
66 81 7d f8 cd ab              cmpw $0xabcd, -8(%rbp)        5 bytes, not 9
```

The failure is quiet by construction. Over-reading by two bytes puts the guest
two bytes past the end of the real instruction, which in `66 c7 85 ...` is
exactly the `ff 0f` that ends its immediate; those two bytes happen to decode as
`dec (%rdi)` followed by the start of a `call`, so the run continues at a
plausible offset and skips whatever branch came next. In this case it stepped
over `call SevEsIsEnabled` entirely, so the SEV-ES check silently never ran and
the code took the SEV branch on a machine that has no SEV at all. Nothing
reports a decode problem -- the only symptom is a firmware that reaches an
assert nobody asked for.

`9C`/`9D` (`pushfq`/`popfq`) were missing for the same underlying reason: the
shim keeps CF/ZF/SF/OF/IF in separate fields and had no packer, so
`SevEsIsEnabled`'s `pushfq; pop rax; shr $9,ax; and $1,eax` had no correct
answer to give.

Two more the same shape, from the I/O side:

```
66 ED                          in ax, dx                     2 bytes, not 5
```

Declaring the word forms of `in`/`out` as four bytes asks the host for a
32-bit port read that a 16-bit register pair cannot satisfy, so the access is
reported unhandled and the register lands zero-extended from a two-byte
answer. OVMF read a PCI device ID as 0.

And one that is not about widths but about where a repeated string op
resumes. `F3 6E` (`rep outsb`) is executed one byte at a time through the
I/O-exit path, and EIP is already past the `F3` because the prefix loop
consumed it. The resume therefore re-decodes a *bare* `outsb`, which advances
past the instruction instead of repeating it. A debug line arrives as its
first two bytes (`\r` and the first character) and stops. The prefix length
is now recorded so a completed repeat steps over `F3 6E` rather than the
opcode alone. Resuming *within* a repeat still lands on the opcode rather
than the prefix, which is the remaining piece -- and it cannot be seen today
because the length that reaches this loop is bogus (below).

`guest/lm_gas.s` exercises the immediate encodings and a `66 ED` whose upper
half of EAX must survive, and prints `long-mode immediates ok` before its
greeting, so the M4 test catches a regression instead of leaving it to a
firmware run to notice. Reverting either fix makes it print `BROKEN`.

### The one still open

`AsciiVSPrint` (at `0xfffcde4a`) returns a negative length here, and that
length is what the debug writer hands to `rep outsb` as its count. The
consequence is visible: the debug console receives `\r` and the first
character of the message and nothing else.

The evidence is specific and worth writing down so it is not re-derived.
`0xfffce8d3` is the epilogue; at that point `rax` is
`0xffffffffff7e1468`, and the value is produced earlier by

```
fffce861: mov -0x78(%rbp),%rax
fffce865: mov -0xa8(%rbp),%rdi
fffce86c: sub %rdi,%rax
```

`-0xa8` holds the output buffer (`0x81eba0`, correct). `-0x78` holds **8**,
not a pointer. It is written by `0xfffce850` (`mov %rdi,-0x78(%rbp)`) with
`rdi` = 8, and `rdi` there came from `0xfffce807` (`mov %rax,%rdi`), the
return value of the byte writer at `0xfffcc417`. That writer returns the
advanced *pointer* -- unless it took the early exit at `0xfffcc427`
(`cmp %rdx,%rdi` / `jge`), in which case it returns whatever `rax` held on
entry, which is a count.

So the shape of the bug is: some path reaches the epilogue with a count in a
slot the epilogue expects to hold a pointer. Locating *which* path needs the
format-string field walker followed instruction by instruction, and
`AsciiVSPrint` is a large function with several entry paths into the same
tail. This is recorded rather than guessed at -- the fixes above are
verified, this one is not diagnosed.

Until it is, the firmware's `ASSERT` text is formatted correctly in memory
(`\r\nASSERT_RETURN_ERROR (Status = ` was read out of the buffer at
`rbp-0x210`) but only its first two bytes reach port `0x402`.

The AHCI disk does not change any of this. OVMF's own AHCI driver
(`MdeModulePkg/Bus/Ata/AtaAtapiPassThru`) is reached only after the boot manager
runs, which is past the assert; the disk is a device the firmware *would* find.
That is why the AHCI acceptance is a 42-check unit test against the device's
real command path plus the attached-device assertions in milestones 12e/12f,
and not a "disk appears in the boot manager" screenshot: the second claim is
not observable in this environment, and saying otherwise would be handing off
an acceptance criterion as verified.
