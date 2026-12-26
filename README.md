# Supermium Updater

> **Unofficial project.** This is not made by or affiliated with the Supermium developers.
> If an official Supermium updater is released, this project will be taken down.

A small native Windows app (runs on **Windows XP and newer**, no .NET needed) that updates the
[Supermium](https://github.com/win32ss/supermium) browser.

## What it does

- Finds your Supermium: the installed copy, or a portable copy on any drive
  (you can also pick it with **Choose location...**)
- Shows the current and the newest version, and a big **Update** button (disabled when you are up to date)
- Detects whether your copy is 32-bit or 64-bit and downloads the matching build
- Downloads only from the official releases at `github.com/win32ss/supermium` over HTTPS (TLS 1.2),
  and checks the SHA-256 before installing anything
- Updates in place and keeps your profile (history, cookies, logins, bookmarks)
- Asks for administrator rights, because installed copies live in Program Files

Tested on Windows XP SP1 (the updater itself; Supermium may need a newer service pack).

## Download

Get `SupermiumUpdater.exe` (or the zip) from the [Releases](../../releases) page.

**Antivirus note:** the exe is not code-signed, and it downloads and starts an installer as administrator,
so a few scanners show a generic "machine learning" false alarm. The full source code is in this repository.

## Build it yourself

You need MinGW-w64 for 32-bit Windows (`i686-w64-mingw32-gcc`, `windres`) on Linux or MSYS2.

1. Download BearSSL 0.6 (<https://bearssl.org>) into `ext/bearssl` and zlib 1.2.11 (<https://zlib.net/fossils/>) into `ext/zlib`
2. `./tools/build-deps.sh`
3. `./build.sh` &rarr; `build/SupermiumUpdater.exe`

Builds are not byte-for-byte identical between runs (the linker stores a timestamp).

## How it works / security notes

- The root certificates are built in (`src/cacerts.c`, generated from the Mozilla bundle with BearSSL's `brssl ta`),
  because Windows XP cannot do TLS 1.2 itself. They age, so an old build may stop connecting.
- Downloads go to a folder only administrators can write to, and are deleted afterwards.
- The official installer deletes its target folder before copying, so the app refuses to use it on a folder that
  may hold other data, and updates portable copies from the `_nonsetup.zip` instead (the old files are kept in `updater-backup`).
- The code is written in C, runs as administrator and has not been audited. Use at your own risk.

## License

MIT, see [LICENSE](LICENSE). BearSSL (MIT) and zlib (zlib license) are used as static libraries.
