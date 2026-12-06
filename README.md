# winiso-slim

Small Linux CLI for reducing a Windows installation ISO to one edition. It uses
`wimlib-imagex` to export a single image from `sources/install.wim`, then asks
`xorriso` to replace that file while replaying the original boot settings.

This keeps the ISO boot layout and setup files from the source image. It can
also delete caller-selected files or directory trees inside the exported WIM
image. This is path-based removal, not Windows component servicing; deleting
system paths can make Windows setup or the installed OS unusable.

## Requirements

- C compiler and `make`
- `xorriso`
- `wimlib` (`wimlib-imagex` command line tools)
- Optional `libudfread` development files to inspect UDF-only media
- `hivexregedit` and FUSE for the Windows 10 app-removal profile

`ntfs-3g` is intentionally not a dependency: standard Windows installation
ISOs store their files in ISO9660/UDF and the Windows image in WIM format. NTFS
support is for mounting NTFS volumes, which this workflow does not need. Adding
it here would add a dependency without doing useful work.

## Build

```sh
make
```

## Use

List the Windows editions in the ISO:

```sh
./winiso-slim list windows.iso
```

Export the desired image index and create a new ISO:

```sh
./winiso-slim build windows.iso 1 windows-single-edition.iso
```

Remove specific WIM paths while building (quote paths containing spaces):

```sh
./winiso-slim build windows.iso 1 windows-custom.iso \
  '/Windows/SomeOptionalFolder' '/Program Files/Example App'
```

Start the interactive terminal menu:

```sh
./winiso-slim tui
```

The TUI supports arrow keys or `j`/`k`, then Enter. It asks for the ISO,
image index, output path, and zero or more WIM paths to delete.

Build a Windows 10 ISO with the built-in `win10-lite` AppX profile:

```sh
./winiso-slim build-win10 windows10.iso 1 windows10-lite.iso
```

The basic profile removes selected consumer AppX packages, their `WindowsApps`
and `AppRepository` payloads, deprovisions them in the offline SOFTWARE hive,
and applies privacy/consumer-content defaults to the default-user hive. It also
disables OneDrive sync through policy. It keeps Defender, Windows Update, WinRE,
and WinSxS. The profile is a fixed Windows 10 app list; it is not a full NTLite
component catalog and has no dependency analysis. The implementation is a C port of the regular, serviceable
AppX-removal workflow in [tiny11-posix](https://github.com/mattmorganpdx/tiny11-posix),
adapted to Windows 10 package identities; it does not include tiny11's Windows 11
registry tweaks or its destructive Core profile.

The profile needs `wimlib-imagex` with FUSE mount support and `hivexregedit`.
On Debian or Ubuntu, install `wimtools libwin-hivex-perl fuse3 xorriso`.
Install a UDF reader library and `mkisofs` to enable UDF-aware listing and
rebuilding, including the Windows 10 profile and bundle actions.

On Void Linux, install the ISO writer and build tools:

```sh
sudo xbps-install -S cdrtools base-devel meson ninja pkg-config
```

Void currently has no `libudfread` package in its main repositories. Build it
from VideoLAN's source, then build this project with its pkg-config file visible:

```sh
git clone https://code.videolan.org/videolan/libudfread.git /tmp/libudfread-src
meson setup /tmp/libudfread-src/build /tmp/libudfread-src --prefix=/usr/local
ninja -C /tmp/libudfread-src/build
sudo ninja -C /tmp/libudfread-src/build install
PKG_CONFIG_PATH=/usr/local/lib/pkgconfig:/usr/local/lib64/pkgconfig make clean all
```

When `libudfread.a` is installed, the Makefile links it statically so the
resulting binary does not need `/usr/local/lib` added to Void's runtime loader
path.

Stage a driver folder onto Windows 10 installation media:

```sh
./winiso-slim build-win10-drivers windows10.iso 1 windows10-drivers.iso ./drivers
```

The driver folder is copied recursively to the ISO root as `$WinPEDriver$`.
Include each driver's complete INF package (INF, CAT, SYS, and any referenced
files). Windows Setup scans this directory and schedules discovered drivers
for the installed OS. Drivers needed by WinPE before Setup can see the disk or
network may still need a customized `boot.wim`; this tool does not service
`boot.wim`. [Microsoft documents the distinction](https://learn.microsoft.com/en-us/troubleshoot/windows-client/setup-upgrade-and-drivers/limitations-dollar-sign-winpedriver-dollar-sign).

Bundle software installers, optionally with drivers:

```sh
./winiso-slim build-win10-bundle windows10.iso 1 windows10-bundled.iso \
  --drivers ./drivers \
  --software ./installers \
  --install-list ./installers.tsv
```

`installers.tsv` has one `relative-filename<TAB>silent-arguments` entry per
line. `.msi` files run through `msiexec /qn /norestart`; `.exe` files require
explicit silent arguments. Keep installer arguments free of command-shell
operators. The installer files are copied under `C:\WinIsoBundle\Software`;
Windows Setup copies a `SetupComplete.cmd` into Windows and runs it before the
first logon. [SetupComplete runs as LocalSystem](https://learn.microsoft.com/en-us/windows-hardware/manufacture/desktop/add-a-custom-script-to-windows-setup?view=windows-10), so use trusted installers and test their silent install flags. Some OEM-key installs disable `SetupComplete`; those editions need an alternate setup hook.

The TUI's **Remove things [CAREFUL]** action asks for **basic** or **advanced**.
Basic runs the fixed Win10 AppX and privacy profile above. Advanced skips that
profile and lets you edit one offline hive with arbitrary key/value operations:
set `string`, `dword`, `qword`, `binary`, or raw `hex:<type-id>` values, delete
values, or delete keys. Use paths relative to the selected hive. The advanced
CLI accepts a `.reg` patch:

```sh
./winiso-slim build-win10-advanced windows10.iso 1 custom.iso SOFTWARE changes.reg
```

Accepted hive names: `SOFTWARE`, `SYSTEM`, `DEFAULT`, and `NTUSER` (the
default-user hive). Advanced edits can break Windows boot, setup, updates, or
installed apps; keep a source ISO backup and test the result before relying on it.

The source ISO is read-only from this tool's perspective. The output path
should not be the same as the input path. Temporary WIM files are written under
`$TMPDIR` (or `/tmp`) and removed after each run. UDF builds also stage a full
copy of the source filesystem there. Ensure enough free space for that tree and
the extracted/exported WIMs. If `/tmp` is a small tmpfs, use a disk-backed path:

```sh
mkdir -p /path/on/disk/winiso-tmp
TMPDIR=/path/on/disk/winiso-tmp ./winiso-slim tui
```

## Current limits

- `build`, `list`, and `build-win10` accept `sources/install.wim` or
  `sources/install.esd`; rebuilt images contain `sources/install.wim`.
- UDF-only media requires `libudfread` and `mkisofs`. All build modes
  extract the UDF tree and write a new UDF/ISO9660 hybrid using the standard
  Windows BIOS and EFI boot images. It requires `boot/etfsboot.com` and
  `efi/microsoft/boot/efisys.bin` in the source tree; it does not preserve the
  original volume identifier or custom El Torito layout.
- `build-win10` accepts `install.wim` or `install.esd` and emits an `install.wim`
  containing the selected edition. Keep at least two WIMs' worth of free space
  under `$TMPDIR` while it builds.
- Requires an xorriso version that supports boot image replay.
- Keeps the original ISO's setup files and boot configuration. It does not
  promise compatibility with every customized/vendor ISO layout.
- Component removal is limited to explicit WIM paths. It does not understand
  Windows package manifests or dependency relationships.
