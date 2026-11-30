# Android Limitations — Read This First

AndroWIN is engineered honestly. These are **physical platform constraints**, not
missing features. The app works *within* them.

## No-root reality

1. Root cannot be silently obtained or replaced with an app permission.
2. **KVM is not guaranteed.** Most Android kernels do not expose `/dev/kvm` to
   ordinary apps. AndroWIN probes the actual device node and *never* infers KVM
   support from the SoC brand (Snapdragon/Exynos/etc). Baseline execution is QEMU TCG.
3. Full hardware passthrough (GPU, modem, camera, fingerprint) is not available to
   normal Android apps. The phone's Adreno/Mali GPU does **not** become a Windows GPU.
4. Camera, fingerprint reader and cellular modem will **not** automatically appear
   as Windows devices inside the VM.
5. VirGL/Vulkan support on the host does not imply a Windows-compatible accelerated
   guest GPU driver. Start with software rendering + reliable framebuffer; add
   acceleration only after real validation.

## Performance expectations

| Guest | Expectation |
| --- | --- |
| Windows 11/10 ARM64 | Realistic primary target; usable speed on flagship SoCs with big RAM |
| Windows x64 via TCG | Substantially slower; suitable for light/legacy use |
| Windows 7/XP x86 via TCG | Lighter guests, workable for retro/legacy apps |

Approximate hardware guidance (targets, not guarantees):

| Mobile hardware | Expected experience |
| --- | --- |
| 4 GB RAM | Very limited |
| 6 GB RAM | Basic lightweight VM if supported |
| 8 GB RAM | Better basic experience |
| 12 GB RAM | Practical multitasking |
| 16 GB+ RAM | Better resource headroom |
| Snapdragon flagship | Potentially good ARM64 virtualization |
| MediaTek / Exynos / Tensor | Depends on kernel & virtualization support |

## Android system constraints & required solutions

| Challenge | Required solution |
| --- | --- |
| KVM unavailable | Reliable TCG fallback, honest UI labels |
| Android kills background processes | Foreground VM service + crash recovery |
| RAM exhaustion | Memory budget, suspension, safe defaults |
| Overheating | Thermal throttling & power profiles |
| GPU incompatibility | Software rendering fallback |
| Storage restrictions | SAF + app-private storage only |
| Screen rotation | Display reconfiguration |
| Battery drain | Power profiles (saver / balanced / max) |

## Legal constraints

- Windows ISOs are never bundled or redistributed. Users import legally obtained
  media and hold their own license/activation rights.
- QEMU is GPL-2.0 — distributing the app means distributing corresponding source.
- Never claim "Windows is bootable" in the UI until a real VM has booted it.

## Product goal (one line)

A **locally running virtual PC** on Android — not a bootloader replacement and not
a native Windows installation on every phone.
