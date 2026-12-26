<p align="center">
  <img width="128" height="128" alt="icon-supermium-updater" src="https://github.com/milevasilev/Supermium-Updater/blob/main/assets/supermium-updater-icon.png" />
</p>

<h1 align="center">Supermium Updater</h1>
<p align="center"><b>One-click updates for Supermium</b></p>

> **Unofficial project.** This is not made by or affiliated with the Supermium developers.
> If an official Supermium updater is released, this project will be taken down.

A small native Windows app (no .NET needed) that updates the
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
