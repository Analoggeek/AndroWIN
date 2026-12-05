// boot-with-v86.mjs - boot the kernel + initramfs under an independent x86
// emulator, so the serial log is evidence rather than an assumption.
//
// Why this exists: this development sandbox has no /dev/kvm, and the host CPU
// exposes no vmx/svm flag, so vmmon cannot actually run a kernel there. The
// initramfs and the loader's handoff can be checked without executing a kernel
// (tools/ and tests/ do exactly that), but "does the serial console show a
// shell prompt" can only be answered by executing the kernel.
//
// v86 is a different emulator with a different device model from KVM and from
// vmmon. It runs the bytes we produced; it does not share our code paths. That
// makes it useful as an independent check of the *image* (kernel + initrd + the
// initramfs's own /init), not of vmmon's boot protocol implementation. Both are
// needed and neither substitutes for the other.
//
//   node boot-with-v86.mjs --kernel bzImage --initrd initramfs.cpio.gz \
//        --bios seabios.bin --vga-bios vgabios.bin --v86 /path/to/v86 [--seconds 60]
//
// Prints the serial port to stdout as it arrives and exits 0 if the shell
// echoed a command back, 1 otherwise.

import { readFileSync } from "node:fs";
import { resolve } from "node:path";

function arg(name, fallback) {
  const i = process.argv.indexOf("--" + name);
  return i >= 0 && i + 1 < process.argv.length ? process.argv[i + 1] : fallback;
}

const kernelPath = arg("kernel");
const initrdPath = arg("initrd");
const biosPath = arg("bios");
const vgaBiosPath = arg("vga-bios");
const v86Root = arg("v86", "/tmp/v86pkg/package");
const seconds = Number(arg("seconds", "60"));
const cmdline = arg("cmdline", "console=ttyS0,115200 panic=-1 ignore_loglevel");
const memMB = Number(arg("mem", "256"));
// Commands typed at the shell once it is up. The marker proves the shell read
// our input and the console carried the answer back, which a banner alone does
// not: a kernel can print its boot log and still have no userspace.
const keystrokes = arg("keys", "echo INITRAMFS-SHELL-OK\nls /\n");

if (!kernelPath || !initrdPath || !biosPath) {
  console.error("usage: node boot-with-v86.mjs --kernel K --initrd I --bios B [--vga-bios V]");
  process.exit(2);
}

const { V86 } = await import(resolve(v86Root, "build/libv86.mjs"));

const emulator = new V86({
  wasm_path: resolve(v86Root, "build/v86.wasm"),
  // Node builds read images from a path, not a Buffer (see v86's
  // examples/nodejs.js); the buffer form is the browser one.
  bios: { url: resolve(biosPath) },
  vga_bios: vgaBiosPath ? { url: resolve(vgaBiosPath) } : undefined,
  bzimage: { url: resolve(kernelPath) },
  initrd: { url: resolve(initrdPath) },
  cmdline,
  memory_size: memMB * 1024 * 1024,
  autostart: true,
  // No screen: the console is the serial port, exactly as with vmmon.
  disable_speaker: true,
});

let serial = "";
let sentKeys = false;

emulator.add_listener("serial0-output-byte", (byte) => {
  const ch = String.fromCharCode(byte);
  serial += ch;
  process.stdout.write(ch);

  // Type once, and only once, a while after the kernel has had time to reach
  // userspace. Typing earlier would put the characters in the kernel's input
  // buffer, where they are read as console input before /init exists -- the
  // log would then show our command echoed by the *kernel*, which proves
  // nothing about a shell.
  if (!sentKeys && (serial.includes("starting busybox shell") || serial.includes("job control turned off"))) {
    sentKeys = true;
    setTimeout(() => {
      for (const ch2 of keystrokes) emulator.serial0_send(ch2);
    }, 1500);
  }
});

const timer = setTimeout(() => {
  emulator.stop();
  const ok = serial.includes("INITRAMFS-SHELL-OK");
  process.stderr.write(
    "\n---\nserial bytes: " + serial.length +
    "\ninitramfs banner: " + (serial.includes("vmmon initramfs") ? "yes" : "NO") +
    "\nshell echoed the command: " + (ok ? "yes" : "NO") +
    "\nkernel panic: " + (/Kernel panic|No working init found/.test(serial) ? "yes" : "no") +
    "\n"
  );
  process.exit(ok ? 0 : 1);
}, seconds * 1000);
