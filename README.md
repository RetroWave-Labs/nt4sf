# NT4 Shared Folders

NT4SF mounts VirtualBox shared folders as drive letters in Windows NT 4.0 (x86). You can open them in Explorer
or use them from a command prompt. Each volume carries the host share's name and respects its read-only setting.

## Install and configure

1. Install the VirtualBox Guest Additions in the guest and restart Windows. NT4SF uses their `VBoxGuest` driver.
2. On the host, open **VM Settings > Shared Folders**, add a folder and enable **Auto-mount**. To assign a drive
   letter, enter it in **Mount point**, for example `S:` for a share named `Docs`. Use a permanent share to keep
   the mapping across VM power cycles.
3. Download `nt4sf-<tag>-setup.exe` from the project's GitHub Releases and run it in the guest as an administrator.
   If you built the installer CD, run `NT4SF.EXE` from the CD instead. Either installer accepts `/S` for unattended setup.
4. Setup lists the mounted drives. For the example above, open `Docs (S:)` in Explorer or run `dir S:\`.

The `Nt4SfDrive` service reads the VM settings when it starts. It assigns requested letters first and picks free
letters from `Z:` down to `B:` for shares with a missing or unavailable preference. Once the letters are exhausted,
any remaining shares stay unmounted. Restart the guest after changing a share, its drive letter or its permissions.

## Check, update or remove

Setup installs `NT4CHECK.EXE` in the `NT4 Shared Folders` directory under Program Files. Run it from a command
prompt. With one mounted share it selects the drive automatically. With several shares it lists the available
letters. For example, run the following command from the installation directory to test drive `S:`.

```bat
NT4CHECK.EXE S:
```

On a writable share the checker creates a temporary directory, tests file operations and compares the data it reads
back. On a read-only share it checks that Windows refuses directory creation. It prints `PASS` or the failed operation.

To update, run the new installer. To uninstall, select **NT4 Shared Folders** in **Control Panel > Add/Remove Programs**.
If Windows reports error 1053 while stopping the driver, close files and Explorer windows on shared drives,
switch command prompts to a local drive and retry. If you mounted the drives with
`NT4MOUNT.EXE`, type `exit` in the prompt it opened.

## Filesystem support

The driver supports directory listings, 64-bit file offsets, read, write, append, truncate, flush, rename and delete.
Close other guest handles to an item before renaming or deleting it. For directories this includes open files below
them. Renaming or replacing the same path on the host during a guest operation can interfere with that operation.

Memory-mapped files, byte-range locks, change notifications, UNC paths and `net use` are unsupported.

## Build on Linux

Install GNU Make, the i686 MinGW-w64 C and C++ compilers, Python 3 with `pefile`, and NSIS 3 with its x86 ANSI
stubs and plug-ins. CD images also require `genisoimage`. Run Make from the repository root.

```sh
make -j4 installer   # Build the standalone installer at build/nt4sf.exe
make -j4 check       # Check driver and console tool imports against NT 4 exports
make -j4 iso         # Build the installer CD at build/nt4sf-install.iso
make -j4 manual-iso  # Build the diagnostics CD at build/nt4sf-manual.iso
```

`make installer` also checks the installer's imports and PE headers. Set `MAKENSIS` to use an alternate NSIS compiler.
Run the diagnostics CD tools from an administrator prompt in the guest.

| Command | Purpose |
| --- | --- |
| `NT4MOUNT.EXE` | Mount shares for a temporary session. Close open files and exit the prompt it opens to unmount. |
| `NT4BOOT.EXE install` / `NT4BOOT.EXE remove` | Install or remove the persistent driver service manually. |
| `NT4CHECK.EXE S:` | Test the mounted shared drive. |
| `NT4TEST.EXE` | Read `nt4sf-test.txt` from a host share named `shared` to check the guest-to-host connection. |

### VirtualBox build inputs

Both local and release builds use [vendor/virtualbox/](vendor/virtualbox/). It contains the Shared Folders client,
the headers it uses, the NT 4 export tables and the upstream license files. The files are copied verbatim from
[VirtualBox commit `b6bea72111fc`](https://github.com/VirtualBox/virtualbox/commit/b6bea72111fcff48f31c57c9f66365b1d3301bb9).

To test another upstream checkout, run `make -j4 VBOX_SRC=/path/to/virtualbox check installer`. To refresh the
vendored copy, take the sources and licenses from the `virtualbox/` directory in the resulting `build/vboxsrc.zip`,
copy `tools/win.x86/exports/nt4/` from the same checkout and update the commit reference above.

### Releases and formatting

Pushing a tag runs the [release workflow](.github/workflows/release.yml) on Ubuntu and publishes
`nt4sf-<tag>-setup.exe`. The setup, drivers and tools carry the same product version. Setup also records it in
Add/Remove Programs. A local build uses the tag on the current commit or, for an untagged commit or source archive,
the single line in [VERSION](VERSION). Set `NT4SF_TAG` to build a specific release label locally.

Use three components for release tags. For example, tag `1.0.0` appears in Explorer as the product version,
and the Windows file version is `1.0.0.0`. A fourth component can be set explicitly for a packaging revision.
Each component must fit in 16 bits. A prefix such as `v` or a suffix such as `-rc.1` is kept in the product
string. A nonnumeric test label uses the numeric version from `VERSION`. Characters outside ASCII letters,
digits and `._+/-` become hyphens in the display label.

To test a tag locally with Docker and `act`, run the following in a clean checkout. It writes
`build/nt4sf-1.0.0-setup.exe` and skips publication.

```sh
printf '%s\n' '{"ref":"refs/tags/1.0.0"}' > /tmp/nt4sf-tag.json
act push -e /tmp/nt4sf-tag.json -P ubuntu-24.04=ghcr.io/catthehacker/ubuntu:act-24.04 --bind
```

Format the project's C and C++ sources with `clang-format -i *.c *.cpp *.h` from the repository root.

## License

Copyright (C) 2026 Gianluigi Tiesi <sherpya@gmail.com>. NT4SF uses the [MIT license](LICENSE) for its original code.
The [third-party notices](NOTICE.txt) identify the bundled components and their licenses. The installer and both
CD images include `VBOXSRC.ZIP` with the VirtualBox sources used by the build and their notices. Setup installs
the archive next to `NT4CHECK.EXE`. Include it alongside any driver you distribute separately.
