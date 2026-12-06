# Changelog for this fork

This repository is a private fork of **New Vegas Recomp for Android v0.162** (MIT, by thetheoryofR), taken from the source tree that Windows Builder v2.2 extracts. Upstream files are unchanged except where listed below. Everything this fork adds that is not an upstream file lives under `fork/`.

Tags:

| Tag | Meaning |
| --- | --- |
| `upstream-v0.162` | The pristine upstream source, exactly as extracted by the builder |
| `heapfix-2026-12-06` | Upstream plus the changes described in this file |

`git diff upstream-v0.162 heapfix-2026-12-06` shows every change.

What is deliberately **not** in the repository: game files, the translated game code that `android/prepare.py` generates, APKs and native libraries (they contain translated game code), signing keys, save files, and raw phone logs. The upstream `.gitignore` already excludes most of these.

---

## 2026-12-06: fix for the game closing after 14 to 26 minutes

Status: built, unit tested on the phone, **not yet confirmed in a real play session** (the fixed APK was not installed when this was written).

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
- **The custom Java changes on the phone build** (picture-in-picture, save backup). The crashes are in the native runtime and that code was identical to stock (see "Changes made on another computer").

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

- Added `0x7284F0`. The build on the phone contains this translated function and stock v0.162 does not, so it is needed to reproduce that build's function set (see below).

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

Not done yet:

- A real play session with the fixed build. The check is to play for more than 30 minutes and confirm `used` in the `FNVHeap` lines levels off.
- `fork/tests/run_device_tests.sh` compiles both tests, but its adb step has not been run end to end (the phone was unplugged by then; the tests above were run by hand with the same commands).

### Known limits and open questions

- About a quarter of the measured growth was 8 MB `VirtualAlloc` blocks. They are now recycled **if** the game releases them. Whether it does was not observable in the snapshot. If it does not, the heap will still grow from that source, more slowly, and the `virtual:` counters will show it.
- "Other live blocks" grew too (22 percent of the measured growth). Some of that is the game legitimately loading data. If a leak remains there the log will show `used` still climbing with flat sound and virtual numbers.
- The released-reservation list holds 512 ranges. If it ever overflows, the smallest range is forgotten and counted under `dropped`.
- Unrelated, noticed in passing: the `WSOCK32` ordinal imports have no shims.

---

## Tools and tests added under `fork/`

| Path | Purpose |
| --- | --- |
| `fork/tools/graft_native_lib.py` | Puts a rebuilt `libfnvprobe.so` into a copy of an existing APK and leaves every other entry untouched. Used to keep the custom Java side of the phone's APK without having its source. Output is unsigned and unaligned. |
| `fork/tools/Sign-And-Install.ps1` | Checks that a keystore is the one that signed the app on the phone, signs the fixed APK, verifies it, and runs `adb install -r`. Refuses a wrong key. Keys and APKs are expected outside the checkout, in `..\keys` and `..\out`. |
| `fork/tests/gheap_test.c` | On-device test of the released-reservation path in `gheap.c`. |
| `fork/tests/ds_test.c` | On-device test of the DirectSound release path. Includes `gheap.c` and `dsound.c` as text to reach their static functions. |
| `fork/tests/run_device_tests.sh` | Builds both tests with the NDK and runs them on a connected phone from `/data/local/tmp`. They do not touch the installed game. |

## How the fixed APK was produced

1. Translate the game with the extra root (needs Ghidra 12.2 and a JDK for it):

   ```
   python -B android/prepare.py "<game folder>" --exe "<game folder>\FalloutNV.exe" --ghidra "<ghidra>\support\analyzeHeadless.bat" --output "<fresh folder>" --startup-group --virtual-tables --code-pointers --startup-roots android/startup_roots.txt
   ```

2. Build (Gradle 8.9, JDK 21, NDK 27.2.12479018):

   ```
   gradle --no-daemon --offline -p android assembleDebug "-PfnvGenerated=<fresh folder>" -PfnvNativeTls=true -PfnvFixedMemory=true
   ```

3. Graft the stripped library from `android/build/intermediates/stripped_native_libs/.../libfnvprobe.so` into a copy of the APK pulled from the phone, then align:

   ```
   python fork/tools/graft_native_lib.py installed-base.apk libfnvprobe.so raw.apk
   zipalign -p -f 4 raw.apk NewVegas-heapfix-unsigned.apk
   ```

4. Sign and install with `fork/tools/Sign-And-Install.ps1`.

An APK signed with a different key than the installed app cannot update it in place. The app would have to be uninstalled first, which deletes the imported game data and the saves unless they are backed up through `run-as` beforehand.

---

## Changes made on another computer (source not in this repository)

The APK on the phone is not a stock v0.162 build and was not built from this checkout. It reports version `0.162-fixed-texture-mips`, was last updated on the phone on 2026-12-04, and is signed with a debug key created on 2026-12-01 19:57 UTC (certificate SHA-256 `1f40e043c8e2fad871b447ae21bbb604599a546cf5900fe342bc948c6796707b`).

What could be established by comparing that APK with a stock build:

- **Picture-in-picture**, so the game keeps running in a small window when switching apps (setting text "Keep playing in a small window when switching apps", a `PIP_SETTING` preference, a slightly larger manifest).
- **Automatic save backup** to a folder (class `org.fnvprobe.SaveBackup`, preferences file `save-backup.xml`, log tag `FNVSaveBackup`).
- **One extra translated function**, guest address `0x7284F0`, which matches the version suffix `fixed-texture-mips`. That root is now in `android/startup_roots.txt` here.
- About 20 KB more Java code in total. The native runtime code was otherwise identical to stock.

The Java source for picture-in-picture and save backup is on that other computer. Until it is added here, the fixed APK is made by grafting the rebuilt native library into the phone's APK (step 3 above), which keeps those features. Adding that source to this repository is the open follow-up.
