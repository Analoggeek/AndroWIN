# Third-Party Licenses

AndroWIN builds on major open-source components. Before any distribution,
complete this table and ship the full license texts alongside the release.

| Component | License | Obligation |
| --- | --- | --- |
| QEMU | GPL-2.0 | Source of QEMU **and our patches** must be offered to recipients; include the GPL-2.0 text |
| EDK II (TianoCore) | BSD-2-Clause-Patent + others | Include copyright notices and license text |
| Pixman | MIT | Include copyright notice |
| GLib | LGPL-2.1+ | Dynamic linking; offer source of the library as required |
| zlib | zlib license | Include copyright notice |
| libslirp | BSD-3-Clause + others | Include copyright notices |
| VirtIO drivers (virtio-win) | BSD-3-Clause (drivers) | Include copyright notices |
| AndroidX / Jetpack Compose | Apache-2.0 | Include copyright notice |

## Windows licensing policy

- AndroWIN **never** bundles, downloads or redistributes Microsoft Windows ISOs.
- Users import their own legally obtained installation media and are responsible
  for Windows licensing and activation inside their VMs.
- Official sources: [Windows 11 ARM64 ISO (Microsoft Learn)](https://learn.microsoft.com/en-us/windows/arm/iso),
  [Windows 11 downloads](https://www.microsoft.com/software-download/windows11).

## Checklist before release

- [ ] GPL-2.0 text shipped; QEMU source + patches published
- [ ] All copyright notices preserved in the APK/AAB and engine package
- [ ] `manifest.json` hashes signed and reproducible
- [ ] No Microsoft ISO or license-key material in any artifact
