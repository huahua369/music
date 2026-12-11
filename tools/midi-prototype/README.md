# MIDI wave-one probe (Windows x64/MSVC)

Standalone CMake project for the [MIDI implementation plan](doc:d1). It does not change or link into the player. Do not ship the probe or treat the local install tree as a completed redistribution package.

Product default bank and release rules are fixed in [MIDI default bank and release compliance](../../docs/decisions/midi-default-bank.md): the shipped default is MuseScore_General 0.2.0 SF3 (MIT); the Gervill candidate stays local-only and must not be packaged. The `<150 ms` unprepared cold-first-play target is still unmet by the SF3, so MIDI release remains blocked until the latency path is resolved.

## Build and run

In an x64 MSVC developer shell, from the repository root, supply the **FluidSynth 2.6.3** headers, the matching runtime DLL, any non-system dependent DLLs, and an acquired SoundFont. Do not add the binary inputs to Git. Example for the upstream 2.6.3 Windows x64 release and the already-installed SDL 3.4.14 static port:

```powershell
$fluid = 'C:/local-inputs/fluidsynth-v2.6.3-win10-x64-cpp11'
$bank = 'C:/local-inputs/MuseScore_General.sf3'
$sdl = "$((Get-Location).Path)/out/vcpkg_installed/x64-windows-static/share/sdl3"
# Set $scratch to this thread's scratch directory or another disposable test directory.
cmake -S tools/midi-prototype -B "$scratch/build" -G Ninja -DCMAKE_BUILD_TYPE=Release `
  "-DSDL3_DIR=$sdl" "-DFLUID_INCLUDE_DIR=$fluid/include" `
  "-DFLUID_DLL=$fluid/bin/libfluidsynth-3.dll" "-DFLUID_RUNTIME_DEPS=$fluid/bin/sndfile.dll" `
  "-DMIDI_SOUNDFONT=$bank"
cmake --build "$scratch/build"
cmake --install "$scratch/build" --prefix "$scratch/install"
python tools/midi-prototype/fixtures.py "$scratch/fixtures"
& "$scratch/install/midi-probe.exe" selftest "$scratch/fixtures"
& "$scratch/install/midi-probe.exe" bench "$scratch/fixtures/long.mid"
```

### Verified SoundFont probe (fixed vcpkg runtime only)

Build against the audited FluidSynth 2.6.3 runtime and install the exact MuseScore_General 0.2.0 SF3 as `midi-runtime/default.sf3`. Use `verified-render <short.mid> [user.sf2]` (under 30 s including the tail). It checks the shipped bank's pinned SHA-256, or checks the selected file's content against the PCM SF2 subset. A rejected custom bank is reported and the verified default is tried once. Both paths read into a bounded, read-only snapshot and pass only that snapshot to FluidSynth; no source path is reopened. The output includes validation/load timings and sample-read evidence.

Build `midi-bank-gate-test` explicitly and run it with the path of a known-good PCM SF2 for host-only policy and callback checks. To also test injected `sfload` failure and default fallback, run the test EXE next to the installed probe and pass the approved SF3 as a second argument. The probe checks the runtime version, not binary identity; the fixed vcpkg DLLs are the build used for verification. The compatibility subset is not a general SF2 validator or a release security guarantee; see [the prototype decision](doc:d13). All other bank-taking commands (`bankcheck`, `selftest`, `bench`, `pcmtest`, `play`, `play-cache`) are the existing trusted-fixture/performance probes, **not** the user-input boundary.

#### Opt-in lightweight candidate (local only)

Keep the normal SF3 install for the baseline. For `verified-render-small <short.mid> [user.sf2]`, place the exact [generated Gervill Emergency GM candidate](doc:d29) next to the probe in `midi-runtime/gervill.sf2`. Its SHA-256 is pinned in the probe, and the same snapshot must also pass the PCM SF2 structure check before FluidSynth loads it. A valid custom PCM SF2 still takes priority; if the custom bank is rejected, only the selected default (Gervill in this mode) is tried. Missing or altered Gervill does not fall back to the SF3. A successful run using the candidate reports `bank=default-gervill`. The regular `verified-render` command still selects `default.sf3`.

Do not commit or distribute the candidate. It is staged manually, not by CMake, and is not the player's default. Run `python tools/midi-prototype/verify-small.py "$scratch/install" "$scratch/fixtures" C:/local-inputs/OpenJDK-Emergency-GM.sf2` to check the candidate, legacy SF3, user fallback, and missing/changed candidate in a disposable copy of the probe install. The gate unit test accepts the exact Gervill path as an optional third path to exercise injected `sfload` rejection with both defaults.

### Realtek first-onset measurements (2026-12-08)

A separate Windows x64 Release probe used SDL 3.4.14 WASAPI (Realtek speakers, 48 kHz stereo, 480 frames) and the fixed FluidSynth 2.6.3/Gervill candidate. Both arms started MIDI and SoundFont preparation after the play action. The cold arm opened the device in parallel; the reuse arm kept the same already-open device and bound empty stream paused before the action. The table measures the action to the first correct SDL postmix block, not to physical speaker output. Accepted trials matched all 76,800 reference frames and the EOF silence.

| Batch | Pairs | Cold device, range (median) | Reused device, range (median) | Reuse <150 ms |
| --- | ---: | ---: | ---: | ---: |
| Uncontrolled background | 12 | 295.6–397.6 ms (304.7 ms) | 68.6–117.8 ms (88.4 ms) | 12/12 |
| Controlled low CPU load | 4 | 277.3–303.2 ms (288.6 ms) | 68.0–88.6 ms (78.5 ms) | 4/4 |
| Controlled high CPU load | 4 | 338.3–419.7 ms (354.9 ms) | 138.2–147.5 ms (142.9 ms) | 4/4 |

The last controlled batch counted only pairs where both arms passed the load criteria. Four of eight attempted high-load pairs were excluded; one excluded reuse trial took 176.1 ms but still produced correct PCM. Another high-load block never passed warmup and ran no audio trials. In the accepted high-load pairs, reuse saved a paired median of 216.5 ms; it moved a median 333.5 ms of device setup before the action. The first-open arm missed 150 ms in every row of the table. These are separate probe results, not a change to the product, the <150 ms cold first-play target, or the <100 ms unprepared seek target. See [the device-state comparison](doc:d38) and [the controlled-load report](doc:d39).

### Session PCM spool

The session spool is opt-in, before player DSP, and uses normal Win32 file I/O on the same thread as rendering. Pass an existing disposable local directory. Each decoder stores at most 128 MiB of contiguous stereo F32 PCM generated by normal pulls, with no background rendering or caching of seek pre-roll. RAM ring hits take priority; uncovered positions still use exact replay. The private file is deleted at last-handle close; a temporary file error disables only the spool. The separate background prefetch spool below adds a worker and must not be confused with this same-thread session spool.

```powershell
$dir = "$scratch/pcm-spool"
New-Item -ItemType Directory -Force $dir | Out-Null
$probe = "$scratch/install/midi-probe.exe"
& $probe pcmtest "$scratch/fixtures" $dir
$env:SDL_AUDIODRIVER = 'wasapi'
& $probe play-cache "$scratch/fixtures/pcm-first.mid" $dir base
& $probe play-cache "$scratch/fixtures/pcm-first.mid" $dir first
& $probe play-cache "$scratch/fixtures/pcm-seek.mid" $dir base 175000
& $probe play-cache "$scratch/fixtures/pcm-seek.mid" $dir miss 175000
& $probe play-cache "$scratch/fixtures/pcm-seek.mid" $dir hit 175000
```

In the `hit` control, sequential rendering prepares PCM without sending audio to the device; `prepare_ms` is excluded from the seek timing. The first 3,072 frames presented to SDL must come from the file. In `miss`, the measured exact seek starts with no prepared PCM. `play-cache` is a controlled fixture probe: it requires 48 kHz stereo postmix and checks silence at 250–650 ms plus two exact-origin waveform windows against an independent continuous render at the fixture's golden target (0 or 175,000 ms), after measuring. Seeks at 174,000, 174,970 or 175,025 ms on `pcm-seek.mid`, or `base` playback of `pcm-missing.mid` or `pcm-stale.mid`, must fail this check. This measures SDL postmix, not physical speaker latency or cold disk access. See the [cache evaluation](doc:d6). `pcmtest` also expects the bank's release tail to remain audible at the 1 s window in `多轨.mid`; the GM-lite candidate's very short release is silent there, so run this spool regression with SF3.

### Background PCM prefetch (prototype)

`prefetch-test` and `prefetch-bench` add a worker-owned FluidSynth instance that renders the timeline from frame zero into a second, thread-safe PCM spool. The worker publishes a contiguous prepared prefix; playback reads that prefix, so a seek inside it only moves the cursor and reads prepared PCM. A target beyond the prefix still uses the existing exact replay, and the worker keeps advancing in the background. The worker never shares its synth with the audio thread. Prepared PCM is sample-identical to the continuous render in `prefetch-test`, and the bounded-prefix case verifies the fallback path.

```powershell
$dir = "$scratch/prefetch-spool"
New-Item -ItemType Directory -Force $dir | Out-Null
$probe = "$scratch/install/midi-probe.exe"
& $probe prefetch-test "$scratch/fixtures" $dir <bank>
& $probe prefetch-bench "$scratch/fixtures/long.mid" $dir <bank>
```

`prefetch-bench` reports the unprepared far seek, the time for the worker to publish 10/50/90/100% of the timeline, and the prepared seek plus first pull at 10/50/90%. A prepared seek is a spool read; an unprepared far seek is still bounded by exact replay. The worker and the audio thread each load the bank, so the prototype pays a second bank instance; the scratch spool is the only other allocation. The spool cap is 128 MiB (about 5.8 minutes at 48 kHz stereo F32); a longer track keeps the exact-replay fallback beyond the prepared prefix. These are prototype measurements, not a change to the `<100 ms` unprepared seek target.

### Other controls

- Repeat with `Debug` in a distinct x64 build directory.
- `bench <long.mid> [bank]` reports parsing, decoder open (including bank load) and the first PCM pull separately. It starts after the DLL loads and does not measure device latency. `selftest` also compares windows around a 179-second seek with a streaming linear reference; it does not allocate the whole recording.
- `bankcheck <bank>` is a headless screening check for a candidate default bank: it selects bank 0 programs 0–127 and bank 128 program 0 explicitly, without FluidSynth's program-change fallback. It plays key 60 for each melodic preset and keys 35–81 for the standard drum kit, at velocity 96. It requires finite PCM with a peak above `1e-5` within 256 ms. Failure can mean a missing preset, an unmapped key, or simply no signal above threshold in that window. This is not a timbre, full key/velocity coverage, or licensing check. Run `selftest <fixtures> [bank]` to exercise the full PCM fixtures against the candidate separately.
- On first MIDI use, the probe disables FluidSynth's own output drivers before creating settings, so it does not enumerate unused devices. Audio still runs through SDL; the WAV path never initializes FluidSynth.
- `verify-install.py <install> <fixtures> <wrong-arch-dll>` checks the x64 install outside its working directory, normal MIDI, and whether WAV still plays if the MIDI DLL, `sndfile.dll`, or the SoundFont is absent or the main DLL is the wrong architecture. Use an existing incompatible DLL as the test input; this does not require a non-x64 build of the player or probe. The script uses temporary copies and SDL's dummy driver. `--dependency` and `--runtime` match the respective local DLL names.
- `midi-probe play <file.mid> [seek-ms [marker-start-ms [bank]]]` uses SDL's default output. Specify `0 0 <bank>` to play a candidate bank without seeking or checking a late marker. The measured onset is at the SDL device postmix, **not** after the physical speaker; the device is open before the timer starts. The optional marker checks sustained nonzero PCM in a 40 ms window measured from onset (try `play device.mid 0 920` for a marker after sequence end). Omit `SDL_AUDIODRIVER` for the host's default device; use `dummy` for a non-audible control. `play long.mid 179000 850` on the generated three-minute fixture exercises long forward seeking without playing the whole fixture. A path override is for this run only and does not change the default install.
- To retain asset notices alongside the probe, pass a semicolon-separated `MIDI_SOUNDFONT_NOTICES`. The older release ZIP already contains a different `SDL3.dll` for its own CLI; the prototype does not use that CLI or include that DLL in its test installation.

## Scope and limits

The parser handles bounded SMF 0/1 PPQN and sends channel events; SysEx, including mid-song GM resets, is not dispatched. SMF2, SMPTE division and RMID are diagnosed, not decoded. The synth checks the SoundFont envelope, caps the bank at 256 MiB and holds it open without write/delete sharing during playback and seek. It uses a fixed 500 ms release window with a 20 ms taper. A far seek outside the background-prefetched prefix still advances all synth events and voices; it does not copy pre-roll PCM into the ring if it would be evicted before the seek returns. The 4-second PCM ring serves near seeks without allocating a whole track. These are prototype controls, not final playback policy. Release and security decisions, including the SF3 transitive dependencies and the latency thresholds, remain governed by the planning document.

Sources: [FluidSynth 2.6.3, 2026-11-22](https://github.com/FluidSynth/fluidsynth/releases/tag/v2.6.3) · [MIDI Association SMF specification](https://midi.org/standard-midi-files-specification) · [MuseScore 3.6.2 release](https://github.com/musescore/MuseScore/releases/tag/v3.6.2) · [MuseScore_General license and source attribution](https://ftp.osuosl.org/pub/musescore/soundfont/MuseScore_General/MuseScore_General_License.md).
