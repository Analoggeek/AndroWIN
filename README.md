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
| 5         | 64-bit world: E820 memory map, IDT for 64-bit, then a real payload | next |
| 4         | VM exit loop: HLT, I/O, MMIO, shutdown handling   | |
| 5         | Bootloader: minimal MBR/ELF loader, load a real kernel | |
| 6         | Storage + input: virtio-blk, virtio-keyboard      | |
| 7         | UEFI (OVMF) + TPM 2.0 emulation                   | |
| 8         | Windows 11 boot bring-up                          | |

## Layout

```
include/     public headers (kvm.h, devices.h, serial.h, log.h, vmmon.h)
src/         main.c (CLI), log.c, kvm.c (all KVM ioctls live here)
src/devices/ emulated hardware, one file per device
tests/       acceptance tests per milestone (shell + later C unit tests)
build/       out-of-tree output (git-ignored)
```

Rules the code follows:

* **Only `src/kvm.c` includes `<linux/kvm.h>`.** Everything else sees opaque
  handles, so KVM version differences are contained in one file.
* **Devices talk to the VMM through `struct device_ops`** — adding hardware
  never touches the main loop.
* **Warnings are errors** (`-Werror`), and every ioctl failure carries a
  readable message via `kvm_last_error()`.

## Milestones 1-4: what the run actually looks like

```sh
make                                        # vmmon + both guest payloads
./build/vmmon -g build/guest/hello.bin
Hello
./build/vmmon -g build/guest/pm.bin
Hello from 32-bit protected mode
./build/vmmon -g build/guest/lm.bin
Hello from 64-bit long mode
./build/vmmon -g build/guest/idt.bin
#UD caught
#GP caught
done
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

Guests can also use the debug port (0xE9): bytes written there appear in the
host log as `dbgport: ...`, independent of the serial console.

`make test` runs the acceptance suite. On a host **without** `/dev/kvm` the
run-loop checks fall back to `tests/fakekvm.c`, an `LD_PRELOAD` shim that
implements the KVM ioctls we use plus a tiny interpreter for the guest payload.
Those results are labelled `FAKE KVM shim` -- they prove the VMM side is wired
correctly, not that hardware works.

## Build & test

```sh
make            # -> build/vmmon
make test       # milestone acceptance tests
make check-kvm  # verify /dev/kvm accessibility
./build/vmmon --help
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
