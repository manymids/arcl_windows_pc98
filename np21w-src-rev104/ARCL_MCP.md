# PC-98 ARCL MCP mode

`np21w` can be launched with `--mcp` to expose its PC-98 instance through
stdio MCP (JSON-RPC 2.0, one message per line). The server follows the ARCL
common spec **v0.6** (`arcl_common_spec.md`, chapter 12 "unified profile");
`arcl_status` returns `"arcl_spec": "0.6"`. The machine id is `pc98`.

The emulator opens its normal window and begins paused, so an agent can use
the deterministic Observe → Think → Act loop without waiting for host time.
When the client closes stdin, the emulator finishes the request it is working
on and exits.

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

## Command line

| Flag | Meaning |
| --- | --- |
| `--mcp` | Start the MCP server with every layer (Control, L0-L4). |
| `--mcp-layers=control,l0,l1` | Start the server with exactly these layers. Words: `control` (always on, may be left out), `l0` … `l4`, `all`. The value may also be the next argument (`--mcp-layers l0,l2`). |
| `--mcp-layers=N` | Deprecated alias kept from v0.5: a single number 0-4 = Control + L0…LN. |

An unreadable `--mcp-layers` value (unknown or repeated word, number above 4)
is reported on stderr and the program exits with status 2. Before v0.6 a comma
list silently became layer 0.

## Replies (spec 12.1, 12.2)

- Success: the `tools/call` result has one `text` block holding the payload
  as JSON, image blocks before it when there are pictures, and the same
  payload as `structuredContent`.
- Tool failure: `isError: true`, payload
  `{"error": {"code": "...", "message": "..."}, machine, frame, state, running}`.
  Codes: `bad_argument`, `unknown_key`, `layer_disabled`, `limit_exceeded`,
  `unsupported`, `not_found`, `path_denied`, `busy`, `internal`.
- JSON-RPC errors: -32700 for a line that is not JSON (id `null`; the next
  line is served normally; a line over 16 MiB is answered the same way),
  -32600 for a batch or a request without a method, -32601 for an unknown
  method, **-32602 for an unknown tool, a tool whose layer is off, or an
  argument of the wrong JSON type** (e.g. `"frames": "5"`). Notifications
  get no reply; `ping` returns `{}`. `initialize` echoes the client's
  `protocolVersion` when it is one of 2025-06-18 / 2025-03-26 / 2024-11-05.
- Every reply, errors included, carries `machine` (`"pc98"`), `frame` (int),
  `state` (`"paused"`/`"running"`) and `running` (bool).
- `frame` is the ARCL frame counter. It counts every emulated frame (MCP-driven
  or free running), is saved next to each state file and restored by
  `arcl_load_state` / `arcl_snapshot load` / `arcl_rewind`, and keeps counting
  across `arcl_reset`.

## Numbers and addresses (12.4)

Addresses, register values and other "hex" inputs take a JSON integer or a
string with a `0x`/`0X`/`$` prefix or an `h`/`H` suffix (`"0xa8000"`,
`"$A8000"`, `"0A8000h"`). A string without one (`"1000"`) is `bad_argument`;
it is never read as decimal (v0.5 read it as decimal, and `"010"` as octal).
Outputs are `"0x"` + lower-case hex. Byte strings are the field `data`,
lower-case hex without spaces, for both reading and writing (`data_hex` is
accepted on input).

Register values are `"0x..."` lower-case strings too (12.4, decided
2027-01-01); `arcl_write_registers` accepts an integer or such a string.

## Tools

The tool list is filtered by `--mcp-layers`; a tool of a disabled layer is not
listed and calling it is a -32602.

| Tool | Layer | Arguments → reply |
| --- | --- | --- |
| `arcl_status` | Control | → `arcl_spec`, `server{name,version}`, `layers`, `fps` (the real PC-98 vertical rate from the GDC, e.g. 56.4), `screen{width,height}`, `features`, `mid_frame`; `stop_reason:"breakpoint"` + `break` after a free-running break |
| `arcl_run` | Control | `frames` (1-36000, required), `text_match`, `until_break` → `frames_used`, `stop_reason` (`frames`/`text_match`/`breakpoint`/`stopped`), `matched_line`, `break` |
| `arcl_pause` / `arcl_resume` | Control | → common fields (`break` on pause after a free-running break) |
| `arcl_reset` | Control | → `reset:true`; releases the input ARCL holds |
| `arcl_save_state` / `arcl_load_state` | Control | `slot` (name `[A-Za-z0-9_-]{1,64}`) **or** `path` → `slot`, `path` (+ `bytes` on save) |
| `arcl_screenshot` | L0 | `x`,`y`,`w`,`h`, `scale` 1-16, `grid`, `path`, `inline` (default true) → PNG image block; `source_width`,`source_height`,`x`,`y`,`w`,`h`,`scale`,`width`,`height`,`format:"png"`,`bytes`,`path` |
| `arcl_audio_record` | L0 | `frames` (required), `path` (a `.wav` name in `arcl-audio/`), `silence_threshold` → `frames_used`,`stop_reason`,`peak`,`rms`,`silent`,`first_sound_sample` (null when silent),`rate`,`channels`,`samples`,`path`,`bytes` |
| `arcl_key` | L0 | `key` (name, see below), `action` press/release/tap, `frames` (tap length, default 1) → `key`, `action`, `frames_used`/`stop_reason` for tap |
| `arcl_type` | L0 | `text`, `frames` (per character, default 1) → `typed`, `dropped`, `frames_used` |
| `arcl_mouse` | L0 | `action` move/press/release/tap, `dx`,`dy`, `button` left/right, `frames` → `mouse{left,right,pending_dx,pending_dy}` |
| `arcl_joypad` | L0 | `port` (0), `button` (up down left right a b), `action`, `frames` → `joypad[{port,held}]` |
| `arcl_clear_input` | L0 | → releases every key, joypad button and mouse button ARCL holds |
| `arcl_input_state` | L0 | → `keys` (canonical names), `joypad` (held buttons per port), `mouse` |
| `arcl_input_macro` | L0 | `steps` → `steps_completed`, `frames_used`, `results`; on failure `failed_step` and `error` |
| `arcl_console_read` | L1 | → `lines` (25 UTF-8 strings), `text`, `cols`, `rows` |
| `arcl_host_dir` | L1 | → `root`, `entries[{name,is_dir,size}]`, `truncated` |
| `arcl_command` | L1 | `command`, `frames` (default 120) → `lines`, `text`, `typed`, `dropped`, `frames_used` |
| `arcl_mount` | L1 | `action` insert/eject/list, `kind` floppy/hdd, `drive` 0-3, `path`, `read_only` → `floppy[]`, `hdd[]` |
| `arcl_registers` / `arcl_write_registers` | L2 | eax…esp, eip, eflags (write); cs ds es ss fs gs, `pc` (linear CS base + EIP) |
| `arcl_read_mem` / `arcl_write_mem` | L2 | `address`, `length` / `data` → `address`, `length`, `data` |
| `arcl_disasm` | L2 | `address` (offset in the current CS, default EIP), `count` → `instructions[{address,length,text}]`, `lines` |
| `arcl_stack` | L2 | `count` words at SS:SP → `address`, `data`, `words` |
| `arcl_breakpoint` | L2 | `action` add/remove/clear/list, `type` exec/read/write/access, `address`, `length`, `id` → `id`, `breakpoints` |
| `arcl_step` | L2 | `count` → `instructions_used`, `frames_used`, `stop_reason` (`step`/`breakpoint`/`stopped`), `break`, `registers`, `pc` |
| `arcl_video` / `arcl_sprites` / `arcl_palette` / `arcl_dma` / `arcl_irq` / `arcl_vram` | L3 | PC-98 hardware inspection |
| `pc98_gdc` / `pc98_egc` | L3 | machine-specific GDC / EGC detail |
| `arcl_snapshot` | L4 | `action` save/load/list/delete (`create`/`restore` are aliases), `name` (`slot`/`snapshot_name` are aliases) |
| `arcl_rewind` | L4 | `action` rewind/configure/clear/status, `frames`, `capacity` 0-600 |
| `arcl_speed` | L4 | `percent` 1-8000 |

### Time (12.3)

`arcl_run`, key/mouse/joypad `tap`, `arcl_type`, `arcl_command`,
`arcl_audio_record` and `arcl_step` advance emulated time and return
`frames_used` (the frames actually completed). A key `tap` holds the key for
exactly `frames` frames; the release happens at that boundary without an extra
frame. `text_match` looks only at text that appears after the call (the count
of matches on the screen must grow). `until_break` works only when it is
given; without it breakpoints neither stop a run nor are recorded.

### Keys (12.6)

`arcl_key.key` is a key name, case-insensitive; replies use the canonical
lower-case name. A number 0-127 is still accepted as a raw PC-98 scan code
(deprecated). An unknown name is the error `unknown_key`.

| Canonical name | Scan code | Aliases |
| --- | --- | --- |
| `a`-`z`, `0`-`9` | as on the keyboard | |
| `return` | 0x1c | `enter`, `ret` |
| `space` | 0x34 | `spc` |
| `escape` | 0x00 | `esc` |
| `backspace` | 0x0e | `bs` |
| `tab` | 0x0f | |
| `shift` / `rshift` | 0x70 / 0x7d | `lshift` |
| `ctrl` | 0x74 | `control` |
| `up` `down` `left` `right` | 0x3a 0x3d 0x3b 0x3c | |
| `home` (HOME/CLR) | 0x3e | `clr`, `home_clr`, `hmcr` |
| `insert` / `delete` | 0x38 / 0x39 | `ins` / `del` |
| `f1`-`f10` | 0x62-0x6b | |
| `minus` `caret` `backslash` (¥) `at` `leftbracket` `rightbracket` | 0x0b 0x0c 0x0d 0x1a 0x1b 0x28 | `yen` = backslash |
| `semicolon` `colon` `comma` `period` `slash` `underscore` (ろ) | 0x26 0x27 0x30 0x31 0x32 0x33 | `ro` = underscore |
| `equal` | 0x4d | `equals`; the main block has no = key, this is the keypad = |
| PC-98 keys: `stop` `copy` `help` `xfer` `nfer` `kana` `grph` `caps` | 0x60 0x61 0x3f 0x35 0x51 0x72 0x73 0x71 | `end` = help, `graph`/`alt` = grph, `capslock` = caps |
| `rollup` / `rolldown` | 0x36 / 0x37 | `roll_up`, `rlup`, `pagedown` / `roll_down`, `rldn`, `pageup` (NP2's own PC-key mapping) |
| `vf1`-`vf5` | 0x52-0x56 | `f11`-`f15` |
| keypad: `kp0`-`kp9`, `kp_minus` `kp_divide` `kp_multiply` `kp_plus` `kp_equal` `kp_comma` `kp_period` | 0x4e 0x4a-0x4c 0x46-0x48 0x42-0x44, 0x40 0x41 0x45 0x49 0x4d 0x4f 0x50 | `kp_slash`, `kp_asterisk`/`kp_star`, `kp_dot` |
| `lwin` `rwin` `app` (PC-9821 keyboards) | 0x77 0x78 0x79 | |

Holding a key across several calls is intentional: `press` → `arcl_run` →
`release`.

`arcl_joypad` drives NP2's ARCL virtual joystick (one port, `port` 0):
`up` `down` `left` `right`, `a` (trigger 1), `b` (trigger 2); `trigger1`/
`trigger2`/`button1`/`button2` are aliases. The v0.5 form `{"held": bitmask}`
(up=1, down=2, left=4, right=8, trigger1=16, trigger2=32) is still accepted.

`arcl_mouse` feeds the PC-98 bus mouse through `mousemng_getstat`, merged with
the host mouse: `move` adds `dx`/`dy`, applied from the next frame (no time
passes); `press`/`release`/`tap` hold the left or right button. The v0.5 form
`{x, y, buttons}` is still accepted (x/y always acted as a relative move;
buttons bit0 = left, bit1 = right).

### Text (arcl_type, arcl_console_read)

`arcl_type` checks the whole text first. ASCII is pressed key by key with NP2's
own paste layout (SHIFT is held for capitals and for the symbols on the shifted
half of a key), each character held `frames` frames; `\r\n` is one RETURN.
Text with non-ASCII characters goes through NP2's Shift-JIS auto-key queue
when the Kanji-paste setting (`knjpaste`, 1 for BASIC or 2 for FEP-less DOS)
is on; then the reply says `method:"kanji_paste"` and `frames` is not used.
When the program takes no key for 600 frames, the rest of the text is dropped:
`dropped` counts it and `note` says so.
Without that setting the non-ASCII characters are dropped and counted in
`dropped`.

`arcl_console_read` decodes the 80x25 text VRAM at 0xA0000: ANK characters,
half-width kana, and JIS kanji (a full-width character fills two cells and is
written once). Attributes are not reported. 40-column and 20/30-line modes are
still read as 80x25.

### Macro (12.7)

```json
{"steps": [
  {"tool": "arcl_key", "args": {"key": "a", "action": "tap", "frames": 2}},
  {"tool": "arcl_run", "args": {"frames": 30}},
  {"tool": "arcl_screenshot", "args": {"scale": 2}}
]}
```

Steps may use `arcl_key`, `arcl_type`, `arcl_mouse`, `arcl_joypad`,
`arcl_clear_input`, `arcl_run`, `arcl_screenshot`, `arcl_console_read` and
`arcl_input_state`, with the arguments the single tool takes (at most 256
steps). All steps are checked before any runs; a bad step gives
`steps_completed: 0` and `failed_step`. A step that fails while running stops
the macro: the reply is `isError` with `steps_completed`, `frames_used`, the
`results` so far, `failed_step` and `error`. Pictures from screenshot steps
are image blocks of the macro reply (`image_index` in the step result). The
v0.5 steps `{"action": "press"|"release"|"tap"|"run"|"type"|"mouse"|"joypad"|"clear", ...}`
and the `{"op": ...}` shorthand are still accepted.

### Screenshot (12.8)

The picture is taken from NP2's screen composer (text + graphics as displayed,
the same source as the screen-save menu) and returned as a PNG image block;
`inline:false` leaves the block out. `w`/`h` of 0 or absent mean "to the
edge". `grid` draws a black line every `grid` source pixels; `true` is 8 (needs `scale` ≥ 2).
`path` also writes the PNG; it must be inside the server's working directory
(a relative path is taken below it; `..`, UNC and other absolute paths are
`path_denied`). Output is limited to 4,000,000 pixels. Window-accelerator (WAB)
output is not part of the picture.

### Saving (12.9)

`arcl_save_state {slot}` writes `arcl-states/<slot>.state` below the working
directory (the launcher `np21w-mcp.cmd` makes that `bin\x64\Release`);
the same name overwrites, different names are different files, and they
survive the process. `path` instead of `slot` saves to a file below the
working directory. Next to each state file, `<file>.arcl` keeps the ARCL
frame counter and the keys and joypad buttons ARCL holds, and `<file>.arcl.pic`
keeps the picture on screen. NP2 draws its screen while a frame runs, so right
after a load its screen buffers still show the old picture; until the next
frame, `arcl_screenshot` returns the saved picture instead (`picture:
"saved_with_state"` in the reply). After `arcl_rewind` the picture is
refreshed only by the next frame. A state is always
taken at a frame boundary: if a breakpoint left the machine inside a frame,
the rest of that frame runs first. `arcl_load_state` of a missing slot is
`not_found`; statsave warnings (e.g. a changed disk image) come back as
`load_flags`.

### Debugging (12.10)

`arcl_breakpoint add` returns `id` (int); `remove` takes `id` (`bp_id` is
accepted). Exec breakpoints use the linear address (CS base + EIP; equal to the
physical address in real mode); read/write/access watchpoints use physical
memory below 0x200000. Whenever breakpoints are set, `arcl_run {until_break:true}`,
`arcl_step` and free running (below) execute instruction by instruction.
Exec breaks stop before the instruction; watchpoints stop after the
instruction that made the access. On a hit, `break` is
`{id, type, pc, address, size, value, is_write, description}`:
`pc` is the linear address of the instruction, taken by `ia32_arcl_step` when
the instruction starts (exact; if an interrupt is accepted at that
boundary, its handler's first instruction is the one reported); `size` is
the access size; `value` is read after the instruction from plain RAM
(conventional memory, extended memory) and is `null` for device memory and
exec breaks. Run, step and resume do not re-check an exec breakpoint on the very
first instruction, so a machine stopped on one can move on.

Free running (12.3, decided 2027-01-01): after `arcl_resume` with
breakpoints set, a hit pauses the machine like a debugger; `arcl_status` and
`arcl_pause` then report `stop_reason:"breakpoint"` and `break` until the next
run, step or resume. This runs every frame instruction by instruction, so it
is slower than normal free running.

Watchpoints see the CPU's data accesses through NP2's `memp_*_fast` accessors.
Accesses that do not go through them (DMA, the paging fast path of
`USE_FASTPAGING`, direct host pages) are not seen.

`arcl_step` executes `count` IA-32 instructions (default 1). Under HAXM it
returns `unsupported`.

### Other notes

`arcl_write_registers` accepts the general registers, `eip`, and `eflags`; it
intentionally excludes segment selectors because changing them safely requires
descriptor-cache updates in the CPU core.

`arcl_sprites` returns `supported:false`: PC-98 has GDC/EGC planar VRAM, not a
hardware sprite/BG object engine. Use `arcl_video`, `arcl_vram`, `pc98_gdc`
and `pc98_egc`; the reply lists the blue/red/green plane bases.

`arcl_host_dir` only lists the host-drive root configured in Neko Project; it
does not accept a path, recurse, or expose other host directories.
`arcl_command` types `command`, sends RETURN, runs `frames` frames (default
120) and returns the console lines. It does not wait for a prompt.

`arcl_rewind` keeps a bounded on-disk ring of states, one per frame advanced by
MCP tools (`arcl-rewind/`, deleted when the server exits, on reset/load, or when
entries are evicted). The default capacity is 0: nothing is captured and
`arcl_run` runs at full speed. `{"action":"configure","capacity":120}` (1-600)
turns capture on; it then saves a state to disk every frame, which makes
`arcl_run` much slower, and `rewind` can go back at most that many frames.
`{"action":"configure","capacity":0}` turns it off again. Capture only reads the machine, so frame counts are not
affected. `rewind` with `frames` restores CPU, devices, frame counter and ARCL
input state, then discards the abandoned future. `arcl_speed` sets the
continuous-run `percent` (1-8000); it never changes how many frames the
fixed-frame tools run.

`arcl_audio_record` advances `frames` frames, records the mixer to a stereo
16-bit WAV in `arcl-audio/` and returns the metrics. `samples` counts sample
frames (one per stereo pair); `first_sound_sample` is the index of the first
sample frame whose level exceeds `silence_threshold` (an absolute 16-bit
level, default 0), counted from the start of the recording.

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

The ARCL code is `win9x/arcl_mcp.cpp` (tools and emulator glue) and the
header-only `win9x/arcl_proto.h` (JSON, argument rules, key table, PNG writer
and JSON-RPC dispatcher; it has no Windows or emulator dependency).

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
for its message loop and rendering. While paused, the emulation thread polls
for requests every 100 ms, so each request can take up to that long to start.
