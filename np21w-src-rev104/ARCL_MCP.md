# PC-98 ARCL MCP mode

`np21w` can be launched with `--mcp` or `--mcp-layers=N` (`N` is `0` through
`4`) to expose its PC-98 instance through stdio MCP (JSON-RPC, one message
per line). `--mcp` defaults to layer `4`; a layer value exposes Control plus
the named layer and every lower layer. The emulator opens its normal window
and begins paused, so an agent can use the deterministic
Observe → Think → Act loop without waiting for host time.

```json
{
  "mcpServers": {
    "pc98": {
      "command": "C:\\path\\to\\np21x64w.exe",
      "args": ["--mcp", "C:\\path\\to\\boot-image.d88"]
    }
  }
}
```

The available ARCL surface includes Control, L0 input, L1 text/media, L2
debug inspection, L3 PC-98 hardware inspection, and L4 time control. The tool
list is filtered by `--mcp-layers`.

| Tool | Purpose |
| --- | --- |
| `arcl_status` | PC-98 machine ID, frame counter, and run state |
| `arcl_run` / `arcl_pause` / `arcl_resume` / `arcl_reset` | Control execution |
| `arcl_save_state` / `arcl_load_state` | Persistent named state slots in `arcl-states/` |
| `arcl_screenshot` / `arcl_audio_record` | Capture a BMP frame, or advance fixed frames while recording mixer output to WAV |
| `arcl_key` / `arcl_type` / `arcl_mouse` / `arcl_joypad` / `arcl_clear_input` | PC-98 input and release-all |
| `arcl_input_state` / `arcl_input_macro` | Input state and ordered input/run timeline |
| `arcl_console_read` / `arcl_mount` | UTF-8 text VRAM and media handling |
| `arcl_host_dir` / `arcl_command` | Configured host-drive listing and command helper |
| `arcl_registers` / `arcl_write_registers` / `arcl_read_mem` / `arcl_write_mem` / `arcl_disasm` / `arcl_stack` / `arcl_step` / `arcl_breakpoint` | CPU, memory, instruction-step, and watchpoint inspection |
| `arcl_video` / `arcl_sprites` / `arcl_palette` / `arcl_dma` / `arcl_irq` / `arcl_vram` / `pc98_gdc` / `pc98_egc` | PC-98 hardware inspection |
| `arcl_snapshot` / `arcl_rewind` / `arcl_speed` | Named snapshot, MCP-frame rewind history, and continuous speed |

`arcl_run` and key `tap` accept `frames` (1–36000) and return `frames_used`.
`arcl_key.key` is the native PC-98 scan code, `0..127`; `action` is `press`,
`release`, or `tap`.  Holding a key across several calls is intentional:
`press` → `arcl_run` → `release`.

`arcl_input_macro` accepts a `steps` array. Each step is one of `press`,
`release`, `tap`, `run`, `type`, `mouse`, `joypad`, or `clear`; key actions
use `key`, timed actions use `frames`, `type` uses UTF-8 `text`, mouse uses
`x`/`y`/`buttons`, and joypad uses `held` (up=1, down=2, left=4, right=8,
button1=16, button2=32). It returns `steps_applied`,
`completed`, and `frames_used`, including for a partially applied sequence.

`arcl_type` injects ASCII directly. UTF-8 Japanese text uses Neko Project's
existing Shift-JIS auto-key path, and requires its `knjpaste` setting to be
enabled (`1` for BASIC-style input or `2` for FEP-less DOS). `arcl_console_read`
decodes PC-98 text VRAM's JIS cells and returns UTF-8 lines.

`arcl_audio_record` is an interval observation: it advances the requested
`frames` (1–36000), records the emulator mixer directly to a stereo 16-bit
WAV, and returns `peak`, `rms`, `silent`, the first non-silent sample, sample
rate, and byte/sample counts. Its optional `path` is a filename only; output
is safely confined to `arcl-audio/` below the emulator working directory.
`silence_threshold` is an absolute 16-bit PCM level (default `0`).

`arcl_rewind` maintains a bounded, on-disk state ring for frames advanced by
MCP fixed-frame operations. `action` is `rewind` (with `frames`), `status`,
`clear`, or `configure` (with `capacity`, 0–600; default 120, 0 disables capture). It restores
CPU, device, frame, and MCP input state at the saved boundary, then discards
the abandoned future branch. UI-driven continuous execution is deliberately
not captured. `arcl_speed` gets or sets the continuous emulation `percent`
(1–8000); it never changes how many frames fixed-frame MCP tools execute.

`arcl_sprites` is exposed so layer-3 clients can discover the platform
constraint directly. It returns `supported:false`: PC-98 has GDC/EGC planar
VRAM, not a hardware sprite/BG object engine. Use `arcl_video`, `arcl_vram`,
`pc98_gdc`, and `pc98_egc`; the response lists the blue/red/green plane bases.

`arcl_host_dir` only lists the host-drive root configured in Neko Project; it
does not accept a path, recurse, or expose arbitrary host directories.
`arcl_command` types `command`, sends Enter, runs the requested number of
frames (default `120`), and returns `arcl_console_read` output. It does not
wait for a prompt yet.

`arcl_write_registers` accepts selected unsigned 32-bit general registers,
`eip`, and `eflags`; it intentionally excludes segment selectors because
changing them safely requires descriptor-cache updates in the CPU core.

`arcl_step` executes `count` IA-32 instructions (default `1`) and returns at
an instruction boundary. `arcl_breakpoint` supports `add`, `remove`, `clear`,
and `list`; its `type` is `exec`, `read`, `write`, or `access`, and `length`
defines a physical-memory range. Watchpoints are active while stepping and
report the accessed address, byte count, and access direction. `arcl_run`
checks an optional UTF-8 `text_match` after every frame; `until_break` uses
instruction-granular execution whenever breakpoints are installed, and stops
at the matching execution breakpoint or memory watchpoint.

## Build

The checked-in x64 project targets Visual Studio 2022's `v143` toolset. Its
YASM command resolves the workspace-local binary at `tools/yasm/yasm.exe`, so
no global PATH edit is necessary. `yasm.exe` is not bundled; place it there first:

```powershell
& 'C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe' `
  .\win9x\np21vs2019.vcxproj /t:Build /p:Configuration=Debug /p:Platform=x64
```

The recommended output is `bin/x64/Release/np21x64w.exe`:

```powershell
& 'C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe' `
  .\win9x\np21vs2019.vcxproj /t:Build /p:Configuration=Release /p:Platform=x64
```

The project disables optimization only for the optional legacy
`hostdrv9x.c` unit in Release x64.  This works around a VS 2022 compiler
internal error while retaining an ordinary non-Debug executable.

## BIOS and MCP launch directory

`pccore.c:getbiospath` first uses the configured `np2cfg.biospath`; when that
is empty it uses the process current directory. Put a legally dumped,
model-compatible `BIOS.ROM` (exactly 98,304 bytes) beside the executable, or
set `biospath` in the emulator configuration. The root `np21w-mcp.cmd` changes to
the Release output directory before launch, so an MCP client cannot make ROM
lookup depend on its own working directory. Copy the ROM to the same output
directory as the chosen Debug or Release executable; the ROM is not bundled
or redistributed by this project.

MCP I/O, Win32 UI, and the emulator core run on separate threads. The MCP
worker only reads/writes stdio; it queues every core operation to the
emulator's existing dedicated emulation thread. The UI remains responsible
for its message loop and rendering.

The rewind ring is intentionally scoped to MCP frame execution and uses
temporary `arcl-rewind/` state files below the emulator working directory.
They are deleted when the MCP server exits, on reset/load, or when old ring
entries are evicted.
