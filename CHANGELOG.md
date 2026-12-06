# Changelog for this fork

This repository is a fork of **[New Vegas Recomp for Android](https://github.com/ImpulsiveFun/Impulse-FONV) v0.162** (MIT), taken from the source tree that Windows Builder v2.2 extracts. That tree matches the upstream repository at commit `64d6698` except that it carries the builder's git housekeeping files (`.gitignore`, `.gitattributes`, `.githooks`) and lacks upstream's SteamStub paragraphs in `README.md` and `BUILD.md`. As of 2026-12-06 none of the fixes below are in the upstream repository. Upstream files are unchanged except where listed below. Everything this fork adds that is not an upstream file lives under `fork/`, except `android/src/main/java/org/fnvprobe/SaveBackup.java`.

Tags:

| Tag | Meaning |
| --- | --- |
| `upstream-v0.162` | The pristine upstream source, exactly as extracted by the builder |
| `heapfix-2026-12-06` | The heap fix as first written: unit tested, not yet built into an installable APK |
| `played-2026-12-06` | The source of the build on the test phone that the play session below confirmed |

`git diff upstream-v0.162 played-2026-12-06` shows every code change. Commits after that tag change documentation only.

What is deliberately **not** in the repository: game files, the translated game code that `android/prepare.py` generates, APKs and native libraries (they contain translated game code), signing keys, save files, and raw phone logs. The upstream `.gitignore` already excludes most of these.

---

## 2026-12-06: fix for the game closing after 14 to 26 minutes

Status: **confirmed in play on 2026-12-06.** Built from this repository, unit tested on the phone, installed as an in-place update (saves and game data kept), and played for 49 minutes without the heap filling: 719 of 2816 MB used when the session ended with the game's own shutdown, where the old build crashed at 2816 MB after 14 to 26 minutes. A slow residual growth remains; see "Play session" below.

### Symptom

The game closed by itself during play. The phone (Samsung SM-S947U, Android 16) had five native crashes of `org.fnvprobe` in its crash buffer:

| # | Time (phone local) | Process uptime | Where the failing allocation came from |
| --- | --- | --- | --- |
| 1 | Dec 4, 19:27:38 | 1592 s | `D3DXCreateTextureFromFileInMemory` > `dds_load` > `surf_pin` > `surf_restore_locked` (`d3d9.c:145`) |
| 2 | Dec 4, 19:41:25 | 824 s | `DS_CreateSoundBuffer` (`dsound.c:186`) |
| 3 | Dec 5, 16:18:35 | 1280 s | `DS_CreateSoundBuffer` |
| 4 | Dec 5, 17:30:47 | 1310 s | `DS_CreateSoundBuffer` |
| 5 | Dec 5, 19:21:31 | 1364 s | `DS_CreateSoundBuffer` |

All five are the same failure: `SIGABRT` on thread `fnv-game`, raised by `abort()` in `bump()` in `recomp/host/gheap.c` (`[gheap] out of guest memory`), reached through `gmalloc`. Crash 1 is a texture load that happened to be the allocation that hit the limit; it is a victim, not a separate bug.

### Diagnosis

The runtime gives the game a 4 GB guest address space. The guest heap is the range `0x40000000` to `0xF0000000` (2816 MB). It is a bump pointer plus power-of-two free lists, so address space that is never freed is never reused, and when the bump pointer reaches the end the process aborts.

The stock phone build is debuggable, so the heap of an idle game process could be read directly through `run-as` and `/proc/<pid>/mem`. After a session of about five minutes:

- 664 of 2816 MB were already used.
- 837 DirectSound buffer objects existed. 782 of them had been released by the game (reference count 0) and still held 142.5 MB. The game had asked for 103.1 MB; power-of-two rounding added about 38 percent. Only 55 buffers (22.9 MB) were still in use.
- `VirtualAlloc` reservations in the heap: one of 200 MB, one of 64 MB, thirteen of 8 MB, and one small one, 368.1 MB in total.

Heap walk of that snapshot (it classified 634 of the 664 MB; the rest was not classified):

| Category | MB |
| --- | --- |
| `VirtualAlloc` reservations | 368.1 |
| Sound buffers already released by the game (leaked) | 142.5 |
| Other live blocks | 83.4 |
| Sound buffers still in use | 22.9 |
| Page allocations and unknown | 14.0 |
| Free | 2.9 |

After the first roughly 290 MB of startup allocations, the next 374 MB of growth was about 38 percent leaked sound, 28 percent 8 MB `VirtualAlloc` blocks, and 22 percent other live data. In the last 150 MB, leaked sound was about 68 percent and the 8 MB blocks about 25 percent. Growth of 75 to 125 MB per minute fills the heap in the 14 to 26 minutes the crashes show.

Ruled out:

- **The GOG executable.** Its hash differs from the one the project was tested with, but its section layout is the same, and 18,211 of the project's 18,236 pinned startup addresses land on function boundaries in it. The translation emitted every function with none skipped.
- **The custom Java changes on the phone build** (picture-in-picture, save backup). The crashes are in the native runtime and that code was identical to stock (see "Picture-in-picture and save backup").

### Root causes

1. **DirectSound buffers were never freed.** `com_Release` only counts the reference count down. `Buf_Release` stopped the voice and removed it from the mixer, but neither the buffer's PCM storage nor the object itself was returned to the heap. Every sound the game ever played stayed allocated.
2. **`VirtualFree` did nothing.** Address space released with `MEM_RELEASE` was never reused, so each `VirtualAlloc`/`VirtualFree` cycle in the game's own allocators consumed guest address space permanently.

Noticed and left alone because they do not grow during play: guest thread stacks are never freed, and the size classes round every block up to a power of two.

### Changes to upstream files

**`recomp/host/dsound.c`**

- PCM storage is allocated through `pcm_new()` with a 16 byte prefix that holds a share count and the size. `DuplicateSoundBuffer` makes two buffers play the same memory, so the storage is reference counted (`pcm_share`, `pcm_drop`) and freed when its last buffer is released, in either order.
- `Buf_Release` detects the final release exactly once (see `com_release_count` below), stops and removes the voice, clears `B_DATA` and `B_SIZE` so the dead object is inert, drops the storage, and retires the object. Stray releases on an already dead object return 0 and change nothing.
- Released interface objects go through a 4096 entry quarantine ring (`retire_object`) before their block is reused. A late call through a pointer the game already released then still finds an inert object instead of whatever was allocated in its place.
- The 3D buffer and 3D listener views created by `QueryInterface` are freed on their final release (`Sub_Release`); before, they leaked too.
- Buffers rejected at creation (unsupported sample format, or the mixer refusing them) free their storage and object instead of leaking them. Same for a failed `DuplicateSoundBuffer`.
- The mixer keeps its own native copy of the PCM (`android_audio.c`), so freeing the guest copy cannot affect playback.
- New `host_dsound_heap_stats()` (live bytes, live buffers, created, released), lock free so it can be called while the heap lock is held. Counters and the quarantine are cleared in `host_dsound_reset()`.

**`recomp/host/com.c`, `recomp/host/com.h`**

- New `com_release_count()`: same as `com_Release` but returns the count before the drop, so an owner can tell the final release (1) from a stray release on a dead object (0). `com_Release` is now a wrapper around it. All other COM objects keep their old behaviour.

**`recomp/host/gheap.c`**

- New released-reservation list (up to 512 ranges, sorted by address, touching neighbours merged). `gvirtual_reserve()` now takes the best fitting released range first, keeping the 64 KB alignment Windows gives reservations, and only moves the bump pointer when nothing fits. If the heap is full it logs and returns 0 so `VirtualAlloc` fails cleanly instead of aborting.
- New `gvirtual_release()`: returns a reservation to that list. The range is zeroed first, as a fresh Windows reservation would be: whole host pages with `madvise(MADV_DONTNEED)`, which also returns the physical memory, and partial edge pages with `memset`.
- New `gvirtual_discard()`: zeroes a released range that lies outside the heap.
- Heap reporting to logcat under the tag `FNVHeap` (see "Diagnostics").
- On exhaustion the allocator still aborts, but first logs the full heap breakdown and sets the abort message (`guest heap exhausted: request N bytes, X of 2816 MB used`), so the reason is in the tombstone.

**`recomp/host/host.h`**

- Declarations for `gvirtual_release` and `gvirtual_discard`.

**`recomp/host/shims_kernel32.c`**

- `VirtualFree` with `MEM_RELEASE` now forgets the reservation and returns its addresses. Only ranges that `VirtualAlloc(NULL, ...)` took from the guest heap are recycled (tracked in `res_heap[]`), so a fixed address reservation chosen by the game can never be handed out twice. Fixed ranges below the heap are zeroed. `dwSize` must be 0 as on Windows (otherwise error 87). An unknown base address is logged (first 16 times) and ignored.
- `MEM_DECOMMIT` is still a no-op: the pages stay mapped, which the game cannot observe.
- `host_virtual_selftest()`, which runs at every app start, gained three stages: release a reservation (6), reserve the same size again and get the same address reading as zero (7), release it again (8). A failure shows as "Virtual-memory check failed at stage N" in the launcher.

**`android/startup_roots.txt`**

- Added `0x7284F0`. This is the crafting callback: pressing A on a recipe at a workbench or campfire calls it through the pointer at `0x011DA614`, so function discovery never finds it. Without it the runtime traps (`FNVCall: Missing target=0x7284f0 caller=0x7abed2`) and drops to the launcher. Found and fixed on the build PC on 2026-12-04 (upstream issue #2); the build on the phone already had it.

### Diagnostics

`adb logcat -s FNVHeap` prints one line:

- every 30 seconds while the game renders (`status`),
- every time the heap grows by another 128 MB (`growth`),
- when `VirtualAlloc` is refused for lack of space (`VirtualAlloc refused`),
- and at exhaustion (`out of guest memory`, priority fatal).

Example from the allocator test:

```
growth: used 1628 of 2816 MB | live 9 MB | small blocks 0 MB, huge 9 MB (idle 0 MB), pages 1618 MB | virtual: 10026 reserve, 9995 release, 9983 reused, 153 MB idle in 24 ranges, 0 MB dropped | sound: 0 buffers 0 MB live, 0 created, 0 released
```

How to read it:

- `used X of 2816 MB` is the bump pointer. This is the number that must stop climbing. The crash is at 2816.
- `virtual: A reserve, B release, C reused` shows whether the game frees what it reserves. If `release` stays near zero while `reserve` climbs, the game keeps its reservations and that part will still grow.
- `sound: N buffers M MB live, created, released` should show `created` and `released` climbing together with a small live count.

### Verification

Done:

- **Allocator test on the phone** (`fork/tests/gheap_test.c`): released ranges are zeroed, merged, split and reused; ordinary blocks are unaffected; 20,000 random reserve and release steps with up to 48 live ranges of up to 8 MB kept the heap at 348 MB (332 MB after the first 4,000 steps), with 9,983 of 10,026 reservations served from released ranges; a full heap makes `gvirtual_reserve` return 0 rather than abort, and released ranges remain usable afterwards.
- **Sound buffer test on the phone** (`fork/tests/ds_test.c`): single buffer, `AddRef`/`Release`, stray releases, duplicates released in both orders, 3D views released in both orders, 40,000 rejected buffers (heap grew 48 KB), then a churn of about 60,000 sounds with at most 64 alive, 14.3 GB requested in total. The heap stayed at 45 to 54 MB. No buffer id was ever registered with the mixer twice.
- **Function set**: the rebuilt library exports exactly the phone build's symbols plus the four new functions (`com_release_count`, `gvirtual_release`, `gvirtual_discard`, `host_dsound_heap_stats`). The set of translated game functions is identical (67,495 emitted, 0 skipped; 3,268 virtual tables with 12,694 methods validated).
- **Packaging**: in the fixed APK every entry except the native library is byte identical to the APK pulled from the phone.

- **Device test script**: `fork/tests/run_device_tests.sh` was run end to end against the phone on 2026-12-06 and both tests passed with the same numbers as above.
- **Build from source**: the APK built from this checkout (heap fix plus the picture-in-picture and save backup source) differs from the APK that was on the phone only in the native library and in the line endings of the two license text files. `classes*.dex`, the manifest and the resources are byte identical, so the Java source in this repository is the phone build's Java.
- **Install**: `adb install -r` succeeded; `firstInstallTime` stayed 2026-12-01 14:37:45, the installed APK hashes the same as the local build, and the save count was unchanged. The launcher's runtime check passed on the new library.

### Play session, 2026-12-06 15:29 to 16:17

Continued a Mojave Wasteland save and played normally (second build of the day, with the `GetObjectInPath` fix below). One `FNVHeap` status line every 30 seconds, 98 in all, and no failure during play. The session ended at minute 49 when the game shut down; the launcher then reported an untranslated function, which is a separate, older gap (see "the launcher reports an untranslated function when the game shuts down" below).

| Minutes | Used MB | Live MB | Small blocks MB | Pages MB | Reservations | Sound buffers live | Created | Released |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 0 | 297 | 3 | 6 | 290 | 6 | 0 | 0 | 0 |
| 5 | 538 | 96 | 148 | 389 | 18 | 28 (12 MB) | 7,560 | 7,532 |
| 10 | 555 | 111 | 165 | 389 | 18 | 31 (18 MB) | 9,561 | 9,530 |
| 15 | 660 | 114 | 229 | 429 | 23 | 51 (25 MB) | 13,372 | 13,321 |
| 20 | 660 | 118 | 230 | 429 | 23 | 29 (13 MB) | 16,880 | 16,851 |
| 25 | 679 | 164 | 248 | 429 | 23 | 39 (21 MB) | 19,322 | 19,283 |
| 30 | 680 | 155 | 249 | 429 | 23 | 29 (17 MB) | 20,365 | 20,336 |
| 35 | 697 | 141 | 249 | 429 | 23 | 35 (12 MB) | 21,134 | 21,099 |
| 40 | 717 | 160 | 250 | 429 | 23 | 33 (19 MB) | 22,111 | 22,078 |
| 45 | 719 | 154 | 252 | 429 | 23 | 29 (8 MB) | 23,054 | 23,025 |
| 48 | 719 | 157 | 252 | 429 | 23 | 32 (15 MB) | 23,643 | 23,611 |

What it shows:

- **The sound leak is gone.** 23,643 buffers were created and 23,611 released; 32 were alive, holding 15 MB. In the old build every one of them stayed allocated.
- **Growth dropped from 75 to 125 MB per minute to between 4 and 5.** After the save had loaded (510 MB at minute 1) the heap reached 719 MB by minute 45 and stayed there until the end. It moved in steps with flat stretches between them (660 MB from minute 15 to 23, 680 MB from minute 25 to 31), which looks like new areas loading rather than a steady leak.
- **Where the remaining growth is.** "Small blocks" went from 107 to 252 MB while live data went from about 105 to about 155 MB, so roughly 100 MB sits in free lists of other size classes (the power-of-two classes cannot reuse each other's blocks). Reservations went from 18 to 23 (40 MB) in the first 15 minutes and stayed there.
- **The game released no reservation.** The two releases in the log are the startup self-test's. The `VirtualFree` change was therefore not exercised by this session; the whole improvement came from the sound buffers.

At 4 to 5 MB per minute the remaining 2097 MB would last seven to eight hours. Whether the growth stops on its own in a long session is not known yet.

Not done yet:

- A session of several hours, to see whether `used` keeps climbing.

### Known limits and open questions

- About a quarter of the measured growth in the old build was 8 MB `VirtualAlloc` blocks. They are recycled **if** the game releases them. In the play session it released none, so that source can still grow: reservations went from 18 to 23 (40 MB) in the first 15 minutes and then stayed at 23.
- "Other live blocks" grew too (22 percent of the measured growth). Some of that is the game legitimately loading data. If a leak remains there the log will show `used` still climbing with flat sound and virtual numbers.
- The released-reservation list holds 512 ranges. If it ever overflows, the smallest range is forgotten and counted under `dropped`.
- Unrelated, noticed in passing: the `WSOCK32` ordinal imports have no shims.

---

## 2026-12-06: game dropped to the launcher when a modulated voice played

Status: fixed and confirmed in play. In the next session the game asked for the effect object at least four times in the first 90 seconds (`FNVAudio: Effect object requested ...`) and kept running until the session ended 49 minutes in.

### Symptom

About 40 seconds into the first session with the heap fix, the game stopped and the launcher came back. The process stayed alive (no tombstone, no exit-info record). The launcher text and `FNVProbe` said:

```
Next Windows dependency:
com!IDirectSoundBuffer8::GetObjectInPath
Rendered frames: 1911. Game draw calls: 395116.
```

### Cause

Not the heap fix. `IDirectSoundBuffer8::GetObjectInPath` had no implementation in `recomp/host/dsound.c` (a `NULL` entry in the method table), and the Android dispatcher stops the game on a call to a missing method.

The game calls it in two places, both right after `SetFX`:

| Guest address | Function (names from the fnv_decomp project) | When |
| --- | --- | --- |
| `0xaecf8f` | `BSWin32GameSound_Prepare` (`0xaec530`) | The sound has flag `0x80000`: a modulated voice, which gets a DirectSound distortion effect |
| `0xaf189f` | `BSWin32GameSound_PrepareReverb` (`0xaf1430`) | Reverb, only when `bEnableEnviroEffectsOnPC` is set. It is 0 in the phone's `FALLOUT.INI`, so this was not the one |

Both callers test the result (`jl` on a negative HRESULT) and carry on without the effect when the call fails. The pointer the first one fills (`this+0x208`) is used nowhere else in the audio code, so a failure leaves nothing dangling. The game never calls `AcquireResources`, the other unimplemented method of that interface.

The heap numbers of that session were as intended up to the stop: `sound: 29 buffers 12 MB live, 509 created, 480 released` at 505 MB used.

### Change

**`recomp/host/dsound.c`**: new `Buf_GetObjectInPath`. It clears the out pointer and returns `DSERR_OBJECTNOTFOUND` (`0x88781161`), which is what DirectSound reports when the effect object is not there. Modulated voices play without distortion. The first four requests are logged under `FNVAudio`.

**`fork/tests/ds_test.c`**: checks the return value, the cleared out pointer and the stack cleanup.

### If it happens again with another method

`Next Windows dependency: <dll>!<name>` in the launcher or under `FNVProbe` names a Windows function or COM method the runtime does not have. Find the call site in the game (the fnv_decomp project names most audio and engine functions; `llvm-objdump -d` from the NDK reads the game executable directly) and see what the game does with a failure before deciding between a stub and a real implementation.

---

## 2026-12-06: the launcher reports an untranslated function when the game shuts down

Status: open, and not specific to this fork. Seen once, at the end of the 49-minute play session.

### Symptom

When the session ended the launcher came back with:

```
Untranslated function: 0xfde54f.
Rendered frames: 198555. Game draw calls: 52335570.
```

`FNVCall` logged `Missing target=0xfde54f caller=0xecce2d esp=0x40020ee0`. The process stayed alive, as with every untranslated-function stop.

### Cause

This is the game's own shutdown sequence, not a failure during play:

- The caller `0xecce2d` is in the C runtime's exit routine, in the loop that walks the table of functions registered with `atexit` (table pointers at `0x1271a8c` and `0x1271a88`) from the last entry backwards.
- The C runtime entry point (`0xecc35d`) calls the game's main function (`0x86a850`) and then `exit` (`0xeccec5`). The guest stack pointer at the stop, `0x40020ee0`, is far above where it sits during play (`0x40020908` in the crafting trap), so the main function had already returned.
- The target `0xfde54f` is `mov ecx, 0x126fbb4` / `jmp 0xacb720`: a compiler-generated thunk that destroys one static object. It is registered at `0xfc78bd` with `push 0xfde54f` followed by a call to `atexit`, so function discovery never sees it as a call target. The range `0xfd0000` to `0xfdf000` holds roughly 2,700 thunks of this shape, and none of them is in the translated function table.

So whenever the game leaves its main loop, for example through Quit in its menu, the first exit-time destructor traps and the launcher shows this message. Upstream's roots file does not list these functions either, so upstream v0.162 should behave the same; that was not tested.

### Not done

No fix yet. The thunks only destroy static objects on the way out, so the likely fix is to end the session cleanly when the game calls `exit` rather than to translate some 2,700 thunks and their destructors. Whether anything the C runtime does after those handlers (flushing open C streams) matters to the game has not been checked. What made the game leave its main loop in that session was not recorded; the phone was unplugged before the rest of the log could be read.

---

## Tools and tests added under `fork/`

| Path | Purpose |
| --- | --- |
| `fork/tools/graft_native_lib.py` | Puts a rebuilt `libfnvprobe.so` into a copy of an existing APK and leaves every other entry untouched. Used to keep the custom Java side of the phone's APK without having its source. Output is unsigned and unaligned. |
| `fork/tools/Sign-And-Install.ps1` | Checks that a keystore is the one that signed the app on the phone, signs the fixed APK, verifies it, and runs `adb install -r`. Refuses a wrong key. Keys and APKs are expected outside the checkout, in `..\keys` and `..\out`. |
| `fork/tests/gheap_test.c` | On-device test of the released-reservation path in `gheap.c`. |
| `fork/tests/ds_test.c` | On-device test of the DirectSound release path. Includes `gheap.c` and `dsound.c` as text to reach their static functions. |
| `fork/tests/run_device_tests.sh` | Builds both tests with the NDK and runs them on a connected phone from `/data/local/tmp`. They do not touch the installed game. |

## How the fixed APK is built

On the PC whose `%USERPROFILE%\.android\debug.keystore` signed the app that is already on the phone (Gradle signs debug builds with that file, so this is normally the PC that built the installed APK):

```
.\Build-Windows.ps1 -GamePath "<game folder>" -OutputPath "<new folder outside the checkout>" `
  -GeneratedPath "<existing generated folder>" `
  -GradleJavaHome "<jdk 21>" -GradleCommand "<gradle 8.9>\bin\gradle.bat" -PythonCommand "<python.exe>" `
  -Offline -SkipGameZip -ShowBuildStages
```

- `-GeneratedPath` reuses a finished translation (67,495 functions, `0x7284f0` in `table.c`). The translation depends on the game executable, `recomp/*.py`, the Ghidra scripts and `android/startup_roots.txt`, none of which the heap fix touches, so the translation from 2026-12-04 was reused. Leave the parameter out and pass `-GhidraHeadless` and `-GhidraJavaHome` to translate again (about 7 minutes).
- `-Offline` needs `third_party/libogg-1.3.6` and `third_party/libvorbis-1.3.7` in the checkout (ignored by git). Leave it out and `tools/get_codecs.py` downloads them.
- Gradle signs the debug APK with `%USERPROFILE%\.android\debug.keystore`. Gradle silently creates a new key if that file is missing, so check the certificate before installing: `apksigner verify --print-certs <apk>`.
- The compile takes about 15 minutes. Result: `New-Vegas-Playable.apk` in the output folder, about 118 MB.
- Install with `adb install -r`. An APK signed with a different key cannot update the app in place; the app would have to be uninstalled first, which deletes the imported game data and the saves.

### On a PC without the signing key

The first heap-fix APK was made on a second PC that had neither the key nor, at that time, the Java source. `fork/tools/graft_native_lib.py` puts a rebuilt `libfnvprobe.so` into a copy of the APK pulled from the phone, and `fork/tools/Sign-And-Install.ps1` signs the result once the key has been copied to `<workspace>\keys\debug.keystore`. Now that the Java source is here the graft is not needed; a normal build plus the right key is enough. That APK was never installed.

---

## Picture-in-picture and save backup

These were written on the build PC on 2026-12-01, were in the APK on the phone from the start, and were added to this repository on 2026-12-06:

- **Picture-in-picture** (`ProbeActivity.java`, `supportsPictureInPicture` in the manifest): a launcher setting, "Keep playing in a small window when switching apps", stored as the `picture-in-picture` preference. On Android 12 and later the game shrinks as part of the home gesture.
- **Automatic save backup** (`SaveBackup.java`, preferences file `save-backup.xml`, log tag `FNVSaveBackup`): copies new and changed saves to a folder chosen through the system folder picker, about every 15 seconds during play, when leaving the app, and when the game closes. It adds and updates only. Restore copies back only the saves that are missing on the device.

Not brought over from that tree: a change to `windows/Build-Launcher.ps1` that lets the builder EXE be compiled from a source ZIP without the git housekeeping files (not needed in a clone), and upstream's README and BUILD.md paragraphs about SteamStub.

## Watching the heap during play

USB can be unplugged while playing if the capture runs on the phone. It records only this app's own log tags:

```
adb shell 'nohup sh -c "logcat -v time -s FNVHeap:V FNVProbe:V FNVCall:V FNVThread:V FNVAudio:I -T 1 | while IFS= read -r l; do echo \"\$l\" >> /data/local/tmp/fnvheap.log; done" >/dev/null 2>&1 &'
adb shell cat /data/local/tmp/fnvheap.log
```

`logcat -f <file>` is not used because it buffers several kilobytes before writing, which would hold back the last lines before a crash. Stop the capture with `adb shell pkill logcat` (on its own: `pkill -f` with the file name also kills the shell that runs it) and delete the file when done.

## Publication, 2026-12-06

The repository was made public on 2026-12-06. For that, `README.md` gained the fork section at its top, `CLAUDE.md` (notes for AI coding sessions in this repository) was added, and `.gitignore` gained `CLAUDE.local.md`.
