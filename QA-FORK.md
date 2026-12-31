# PCSX2 QA fork

Small changes on top of upstream PCSX2 for scripted, headless test runs (driven by a harness such as the
translate-retro-game skill's `emu.py`). Upstream GUI behaviour, settings and emulation accuracy are unchanged.
Commits are prefixed `agent-qa:`.

## pcsx2-headless (`pcsx2-headless/`)

A Qt-free, console-only executable statically linked against `PCSX2` and embedded Lua 5.4.7: no window
(`WindowInfo::Type::Surfaceless`), no audio device (`nullout`), no host input sources (SDL/XInput/DInput disabled),
no speed limit, no crash reporter, and in-memory settings (nothing shared across parallel runs).

```
pcsx2-headless ROM --out DIR --bios FILE [--memcard FILE] [--timeout S]
    [--route FILE] [--frames N] [--shot-every N] [--shots a,b]
    [--state-in S] [--state-out S] [--state-every N]
    [--mash N] [--mash-hold N] [--mash-key K]
    [--renderer sw|dx11|dx12|vulkan] [--sw-threads N] [--raw-aspect] [--slowboot]

pcsx2-headless ROM --out DIR --bios FILE --lua SCRIPT [--memcard FILE] [--timeout S]
```

- **Disc input:** Accepts `.iso`, `.bin`, `.chd`, and `.cue` (automatically resolves `.cue` to its referenced `.bin`).
- **Native driver (no `--lua`):** Plays a route (`FRAMES BUTTONS` lines) or `N` frames, writes aspect-corrected PNG
  screenshots (`fNNNNNN.png`, `final.png`) using `MTGS::SaveMemorySnapshot` + single-call zlib-level-1 PNG encoding,
  saves/loads standard PCSX2 `.p2s` savestates by path (`VMManager::SaveState`/`LoadState`), isolates Slot 1 memory
  card as `DIR/memcard1.ps2` (copied from `--memcard` or freshly created 8 MB card), writes `log.txt`, and exits with
  a real code (`0` ok, `2` error, `124` timeout, `134` failed PCSX2 check).
- **No message boxes:** a failed PCSX2 check (`pxAssertRel`) prints `[ASSERT] frame N, EE pc X ra Y: file:line ...` to
  stderr and exits with `134`, also with `--play`. Look at `pc`/`ra` first: `ReadFIFO_VIF1` there means the game read a wild
  pointer, for example in a bad patch.
- **Lua 5.4 (`--lua`):** Exposes `pcsx2.*`:
  - `on_frame(fn)`, `set_input(spec_or_table)`, `screenshot(path[, aspect])`, `save_state(path)`, `load_state(path)`,
    `quit(code)`, `frame()`, `serial()`, `crc()`
  - `read8/16/32/64`, `write8/16/32/64`, `read_bytes`, `write_bytes`, `read_iop8/16/32`, `write_iop8/16/32`
  - `dump_ram(path)` (32 MB EE RAM), `dump_iop_ram(path)` (2 MB IOP RAM), `dump_vram(path)` (4 MB GS VRAM)
  - `pc([cpu])`, `get_reg(name[, cpu])`, `set_reg(name, val[, cpu])`
  - `input()` (the pad state of this frame as a route spec), `set_title(text)`, `key(name)` (`--play`: held, or tapped
    since the last call; PCSX2 key names), `copy_memcard(path)` (Slot 1 as written so far, with the checksum PCSX2
    compares when it loads a state), `save_state(path, true)` (zipped on a thread, no wait)
  - `on_exec(addr, fn[, cpu])`, `on_read(lo, hi, fn[, cpu])`, `on_write(lo, hi, fn[, cpu])`, `clear_hooks()`

### `--play`: the same core in a window (Windows)

```
pcsx2-headless ROM --out DIR --bios FILE --lua SCRIPT --play [--ini PCSX2.ini] [--pause-unfocused] [--memcard FILE]
```

For a person playing a build while a script watches (translate-retro-game's `humanqa.py`): a resizable window, sound,
normal speed, and the player's controls. Every other setting stays as in a headless run, Software GS included, so a
state and route taken here replay on the same machine, without the window.

- **Controls:** `[Pad1]`, `[InputSources]`, `[SPU2/Output]` and the `TogglePause`, `ToggleTurbo`, `HoldTurbo` hotkeys
  come from `--ini` (PCSX2's defaults without it: Space, Tab, Period). When `[Pad1]` has no controller, the first one
  plugged in is mapped next to the keyboard. State, reset and graphics hotkeys are left out: they would break a replay.
- **Input is replayable:** the host pad is applied once per frame, before `on_frame`, rounded to what a route line
  holds (sticks to 0.01, buttons fully pressed or not). Pressure-sensitive buttons and the Analog toggle are not passed on.
- `--pause-unfocused` pauses while another window has the focus. Closing the window ends the run with exit code 0.
- States can be saved right after a memory card write, which PCSX2 otherwise refuses for 5 s: keep `copy_memcard`'s
  copy with the state.

## Core changes from upstream

- `pcsx2/Input/InputManager.{h,cpp}`: adds an optional `SetPadInputCallback` that receives bound host pad input in
  place of the emulated pad (`--play`). When unset, upstream behaviour is identical.

- `pcsx2/DebugTools/Breakpoints.{h,cpp}`: adds optional `SetExecHookCallback` and `SetMemHookCallback` hooks invoked
  from `HandleBreakpointHit` / `HandleMemCheckHit`. When a callback handles a hit and returns `true`, execution
  continues under the EE/IOP dynarec without pausing the VM. When unset, upstream behaviour is identical.
- `pcsx2/x86/ix86-32/iR5900.cpp` and `pcsx2/x86/iR3000A.cpp`: pass the exact accessed address, access size, and
  read/write flag from `recMemcheck` / `psxRecMemcheck` through to `HandleMemCheckHit` (preserving `rcx`/`rdx` across
  the call).
- `pcsx2/GS/GS.{h,cpp}`: adds `GSDumpLocalMemory(std::vector<u8>&)` to copy the 4 MB GS VRAM (`m_mem.m_vm8`) on the
  GS thread.
- `pcsx2/SPU2/{Mixer.cpp,Reverb.cpp,defs.h}`: adds a null-output fast path (`spu2MixNull` / `DoReverbNull`) when
  `SPU2/Output` `Backend = Null` and audio capture is inactive, skipping 28-sample ADPCM PCM decoding, 4-tap
  Gaussian interpolation, reverb FIR DSP, and float/DCFilter output while keeping AutoDMA (`ReadInput`), ADSR,
  ENDX, pitch-modulation sources, and voice/capture/reverb IRQs intact.

## Building (Windows x64)

Download prebuilt dependencies (`pcsx2-windows-dependencies.7z` from `PCSX2/pcsx2-windows-dependencies`) into `deps/`,
then from a VS 2022/2026 x64 developer prompt:

```bat
cmake . -B build-headless -G Ninja -DCMAKE_BUILD_TYPE=Release ^
    "-DCMAKE_PREFIX_PATH=%cd%\deps" -DENABLE_QT_UI=OFF -DENABLE_GSRUNNER=OFF -DENABLE_TESTS=OFF -DDISABLE_ADVANCE_SIMD=ON
cmake --build build-headless --target pcsx2-headless
```
