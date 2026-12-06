# Notes for a Claude session in this repository

Read `CHANGELOG.md` first: it has the diagnosis, every change against upstream, and what was verified. This file holds what the code and the changelog cannot tell you. `fork/notes/evidence-2026-12-04.md` has the trimmed, app-only log evidence for the crafting fix and the first heap crash.

The owner's checkout also has an untracked `CLAUDE.local.md` with the specifics of their PCs and phone (which PC holds the signing key, where backups and build outputs are). Read it when it exists.

## State on 2026-12-06

- Crafting trap (`0x7284f0`): fixed 2026-12-04, confirmed in play.
- Guest heap exhaustion (game closes after 14 to 26 minutes): fixed and confirmed in a play session on 2026-12-06 (719 of 2816 MB used after 49 minutes; the session ended with the game's own shutdown). Growth of 4 to 5 MB per minute remains; see "Open items".
- Game stopping on a modulated voice (`GetObjectInPath`): fixed and confirmed in the same session.
- The code of that build is tagged `played-2026-12-06`.
- Picture-in-picture and save backup source: in this repository since 2026-12-06.
- The repository has been public since 2026-12-06.

## Rules

This repository is public:

- Commit with a GitHub no-reply address. Check `git config user.email` in a fresh clone before the first commit; a PC's global setting may be a personal address.
- Nothing personal goes into files or commit messages: no names, email addresses, device serial numbers, firmware fingerprints, time zones, or paths that contain a user name.
- Never commit game files, translated game code (`generated`), APKs, native libraries, signing keys, saves, or raw phone logs. Run `git config core.hooksPath .githooks` once per clone to enable the commit guard.
- The owner posts to GitHub upstream themselves. Don't comment, open issues or open pull requests upstream unless asked, and keep upstream issue links out of commit messages (GitHub turns them into a notice on the upstream issue). Pushing to this fork is fine.

The phone holds saves that exist nowhere else:

- Don't uninstall the app, clear its data, or force-stop it without asking. The saves live in its app data. Never uninstall to get around a signature mismatch.
- Ask before injecting input (`adb shell input ...`) and before `adb logcat -c` (it discards every app's recent logs).
- Unfiltered logcat contains the owner's other apps. Filter to this app's tags (they all start with `FNV`: `FNVHeap`, `FNVProbe`, `FNVCall`, `FNVThread`, `FNVAudio`, `FNVSaveBackup` and others) or its pid before saving or quoting anything.
- Take a save backup before every install (command below).
- An earlier go-ahead to work without asking belongs to the session it was given in. A new session asks again before touching the phone.

## Build tools

- The upstream Windows builder caches Gradle 8.9, JDK 21 (for Gradle), JDK 25 (for Ghidra) and Ghidra 12.2 under `%LOCALAPPDATA%\NewVegasBuilder`, and its own Android SDK in `android-sdk` there when it had to download one.
- A standard Android SDK is at `%LOCALAPPDATA%\Android\Sdk` (platform 35, build-tools 34.0.0, NDK 27.2.12479018, CMake 3.22.1, adb in `platform-tools`, usually not on PATH).
- On Windows use a real Python 3.12 or later, not the MSYS `python` that Git Bash puts on PATH.
- Gradle signs debug builds with `%USERPROFILE%\.android\debug.keystore` and silently creates a new key when that file is missing. Compare `apksigner verify --print-certs <apk>` with the certificate of the installed app before installing.
- `gh` is not needed; `git` reaches GitHub through the stored Git Credential Manager login.

## Phone

- Package `org.fnvprobe`, activity `org.fnvprobe.ProbeActivity`, library `libfnvprobe.so`, game thread `fnv-game`. The app is debuggable, so `adb shell run-as org.fnvprobe ...` reaches its files.
- Saves: `files/game/UserDocuments/My Games/FalloutNV/Saves` in app data.
- Save backup (from Git Bash; `exec-out` keeps the bytes intact):

      adb exec-out "run-as org.fnvprobe tar -cf - -C files/game UserDocuments" > fnv-saves-backup.tar
      tar -tf fnv-saves-backup.tar | grep -c '\.fos$'

  In PowerShell run it through `cmd /c` so the stream is not re-encoded.
- After an install, `firstInstallTime` in `dumpsys package org.fnvprobe` must be the same as before (proves an update, not a reinstall).

## Telling the failures apart

- **Game drops to its launcher, process stays alive**: an untranslated function. `adb logcat -d -s FNVCall FNVProbe FNVThread` shows `Missing target=0x...`. A code address (`0x401000` to `0xFFFFFF`) gets appended to `android/startup_roots.txt`, which needs a new translation (do not reuse `generated`). After the drop the app stops consuming gamepad buttons, so B becomes Android BACK and backgrounds the app; users call this "it closed".
- **Game drops to its launcher with `Next Windows dependency: <dll>!<name>`** (launcher text and `FNVProbe`): the game called a Windows function or COM method the runtime does not implement. Nothing logs the caller, so find the call site in the executable. `GetObjectInPath` on 2026-12-06 was one of these (changelog).
- **`Missing target=0xfde54f caller=0xecce2d`**, or another target between `0xfd0000` and `0xfdf000` with that caller: the game shut down normally and its exit-time destructors are not translated (changelog). Not a failure during play.
- **Process dies with SIGABRT on `fnv-game` in `bump()`**: guest heap exhaustion. The `FNVHeap` lines and the tombstone's abort message say what filled it.

## Reading the game's code

- The fnv_decomp project (https://github.com/momusdigital/fnv_decomp, public) has named, decompiled functions by guest address; grep it for an address such as `0x00aec530`. The audio code is in `src/staging/blk_00ae0000_*.cpp`.
- `llvm-objdump -d --x86-asm-syntax=intel --start-address=... --stop-address=... FalloutNV.exe` from the NDK's `toolchains/llvm/prebuilt/windows-x86_64/bin` disassembles the game executable directly.
- To find every caller of a COM method, look for `mov reg, [reg + <slot*4>]` followed by `call reg` in the range of interest.

## Things that cost time

- The fix's device tests log under `FNVHeap` too (including a deliberate `VirtualAlloc refused`). Don't run them while a play session is being recorded.
- `logcat -f` buffers; see "Watching the heap during play" in the changelog.
- Heredocs in the Bash tool on Windows halve backslashes. Put scripts with backslashes in a file.
- `adb shell getevent -lt` to a file writes nothing until the device-side process is killed. Use `adb shell -tt` and stop it with `adb shell pkill -u shell getevent`.
- The phone's toybox `grep -E` has no `\s` or `\d`, and its `sh` does 32-bit arithmetic. Pull output and compute on the PC.
- `llvm-objdump` or `llvm-strings` over the whole 117 MB library takes minutes. Pass tight address ranges.
- `prepare.py` creates its temp folder inside `android\`; with the folder open in VS Code a locked file made cleanup fail with WinError 32 after the translation was already complete. Check `generated` and rerun.

## Open items

1. Residual heap growth of 4 to 5 MB per minute (changelog, "Play session"): a session of several hours will show whether it stops. It sits in the small size classes (blocks freed in one class cannot serve another) and in reservations the game never releases. If it turns out to matter, the next step is the allocator itself, for example splitting and merging free blocks, not the sound code.
2. Modulated voices play without their distortion effect (changelog, `GetObjectInPath`).
3. The launcher reports `Untranslated function: 0xfde54f` when the game shuts down (changelog). Likely fix: end the session cleanly when the game calls `exit`.
4. The owner's call: whether to offer the fixes upstream.
