# winiso-slim

Small Linux CLI for reducing a Windows installation ISO to one edition. It uses
`wimlib-imagex` to export a single image from `sources/install.wim`, then asks
`xorriso` to replace that file while replaying the original boot settings.

This keeps the ISO boot layout and setup files from the source image. It does
not remove individual Windows components or service the Windows image.

## Requirements

- C compiler and `make`
- `xorriso`
- `wimlib` (`wimlib-imagex` command line tools)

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

The source ISO is read-only from this tool's perspective. The output path
should not be the same as the input path. Temporary WIM files are written under
`$TMPDIR` (or `/tmp`) and removed after each run. Ensure you have enough free
space for the extracted and exported WIMs.

## Current limits

- Expects `sources/install.wim`; ISOs containing only `install.esd` are not
  supported yet.
- Requires an xorriso version that supports boot image replay.
- Keeps the original ISO's setup files and boot configuration. It does not
  promise compatibility with every customized/vendor ISO layout.
