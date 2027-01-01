/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2026, manymids */
/* ARCL MCP server for Neko Project 21/W (ARCL common spec v0.6, chapter 12).
 * The stdio thread never accesses emulator state directly; requests are
 * executed by arcl_mcp_poll() on the dedicated emulation thread.  The JSON,
 * argument, key-name and JSON-RPC rules live in arcl_proto.h. */
#include "compiler.h"
#include "arcl_mcp.h"
#include "pccore.h"
#include "np2.h"
#include "parts.h"
#include "codecnv/codecnv.h"
#include "keystat.h"
#include "statsave.h"
#include "bmpdata.h"
#include "vram/scrnsave.h"
#include "vram/dispsync.h"
#include "i386c/cpucore.h"
#include "i386c/cpumem.h"
#include "io/iocore.h"
#include "vram/palettes.h"
#include "fdd/diskdrv.h"
#include "diskimage/fddfile.h"
#include "sound/sound.h"
#include "timing.h"

#include <stdio.h>
#include <string>
#include <deque>
#include <vector>
#include <process.h>
#include <math.h>

#include "arcl_proto.h"

#ifdef snprintf
#undef snprintf
#endif

using arcl::Json;
using arcl::Args;
using arcl::ToolResult;
using arcl::ToolFailure;
using arcl::RpcError;
using arcl::jint;
using arcl::jstr;
using arcl::jbool;
using arcl::hex;

namespace {

const char* const SERVER_NAME = "np21w-arcl";
const char* const SERVER_VERSION = "0.6.0";
const char* const MACHINE = "pc98";
/* Physical range the memory tools accept (as before: main memory and the
 * first MiB of extended memory). */
const UINT32 PHYS_LIMIT = 0x200000;

struct Request {
	std::string json, reply;
	HANDLE done;
	Request(const std::string& value) : json(value), done(CreateEvent(NULL, TRUE, FALSE, NULL)) {}
	~Request() { CloseHandle(done); }
};
CRITICAL_SECTION queue_lock;
bool queue_ready = false, server_running = false;
HANDLE server_thread = NULL;
std::deque<Request*> requests;
volatile LONG frame_number = 0;
bool held_keys[128] = {};
int layer_mask = arcl::LAYER_BITS_ALL;

struct Breakpoint {
	int id;
	std::string type;
	UINT32 address;
	UINT32 length;
};
struct BreakHit {
	bool hit;
	int id;
	std::string type;
	UINT32 pc;       /* linear address of the instruction that hit */
	UINT32 address;  /* accessed physical address (exec: = pc) */
	UINT length;     /* access size in bytes (exec: 0) */
	bool write;
	BreakHit() : hit(false), id(0), pc(0), address(0), length(0), write(false) {}
};
std::vector<Breakpoint> breakpoints;
int next_breakpoint_id = 1;
bool watch_execution = false;
BreakHit break_hit;
UINT32 current_pc = 0;
/* The first instruction of a run/step/resume does not re-check exec
 * breakpoints, so a machine stopped on one can move on. */
bool skip_exec_check = false;
/* A break taken while free running (arcl_resume), reported by status/pause. */
BreakHit free_run_break;

struct AudioStats {
	bool active;
	UINT threshold;
	UINT64 frames;
	UINT64 sum_squares;
	UINT peak;
	SINT64 first_non_silent;  /* sample-frame index from the start, -1 = none */
	AudioStats() : active(false), threshold(0), frames(0), sum_squares(0), peak(0), first_non_silent(-1) {}
};
AudioStats audio_stats;

struct RewindEntry {
	LONG frame;
	std::string path;
	bool keys[128];
	bool mouse_left, mouse_right; long mouse_dx, mouse_dy; /* held or waiting, by arcl_mouse */
	SINT16 mouse_x, mouse_y;
	UINT8 mouse_buttons, joypad;
};
std::deque<RewindEntry> rewind_history;
/* Default kept at 120: one statsave per MCP-driven frame, which is what makes
 * arcl_run slow (README).  Capture only reads the machine, so frame counts and
 * frames_used are not affected; changing the default is the owner's call. */
size_t rewind_capacity = 0; /* 0: no per-frame capture until arcl_rewind configure turns it on (owner's decision, 2027-01-01) */
bool rewind_loading = false;

/* NP2 renders the picture while a frame runs, so right after a state load
 * its screen buffers still hold the old picture.  The picture is saved next
 * to each state file and shown by arcl_screenshot until the next frame. */
std::vector<UINT8> loaded_rgb;
int loaded_w = 0, loaded_h = 0;
LONG loaded_frame = -1;

/* MCP mouse, merged into the host mouse by arcl_mcp_mouse_overlay(). */
long mouse_dx = 0, mouse_dy = 0;
bool mouse_left = false, mouse_right = false;

std::basic_string<OEMCHAR> oem_path(const std::string& utf8);
void clear_rewind_history();
bool capture_rgb(std::vector<UINT8>& rgb, int* width, int* height);

LONG frame_now() { return InterlockedCompareExchange(&frame_number, 0, 0); }

/* ------------------------------------------------------------ host paths */

std::string cwd_utf8() {
	WCHAR buffer[MAX_PATH];
	DWORD n = GetCurrentDirectoryW(MAX_PATH, buffer);
	if (n == 0 || n >= MAX_PATH) return std::string(".");
	int length = WideCharToMultiByte(CP_UTF8, 0, buffer, -1, NULL, 0, NULL, NULL);
	if (length < 1) return std::string(".");
	std::string out(length, '\0');
	WideCharToMultiByte(CP_UTF8, 0, buffer, -1, &out[0], length, NULL, NULL);
	out.resize(length - 1);
	return out;
}
std::string folder(const char* name) {
	std::string path = cwd_utf8() + "\\" + name;
	CreateDirectory(oem_path(path).c_str(), NULL);
	return path;
}
bool file_exists(const std::string& path) {
	DWORD a = GetFileAttributes(oem_path(path).c_str());
	return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
UINT64 file_size(const std::string& path) {
	WIN32_FILE_ATTRIBUTE_DATA info;
	if (!GetFileAttributesEx(oem_path(path).c_str(), GetFileExInfoStandard, &info)) return 0;
	return ((UINT64)info.nFileSizeHigh << 32) | info.nFileSizeLow;
}
/* A host file a client names (state or screenshot `path`): relative paths are
 * taken below the server's working directory, absolute ones must be inside
 * it; ".." components, UNC and device paths are refused (spec 5.4). */
std::string allowed_path(const std::string& path) {
	if (path.empty()) throw arcl::bad_argument("path must not be empty");
	std::string p(path);
	for (size_t k = 0; k < p.size(); ++k) if (p[k] == '/') p[k] = '\\';
	if (p.compare(0, 2, "\\\\") == 0) throw ToolFailure("path_denied", "UNC and device paths are not allowed: " + path);
	size_t start = 0;
	for (;;) {
		size_t end = p.find('\\', start);
		std::string part = p.substr(start, end == std::string::npos ? std::string::npos : end - start);
		if (part == "..") throw ToolFailure("path_denied", "\"..\" is not allowed in a path: " + path);
		if (end == std::string::npos) break;
		start = end + 1;
	}
	std::string root = cwd_utf8();
	bool absolute = (p.size() >= 2 && p[1] == ':') || p[0] == '\\';
	if (!absolute) {
		if (p.find(':') != std::string::npos) throw ToolFailure("path_denied", "':' is not allowed in a relative path: " + path);
		return root + "\\" + p;
	}
	std::string lp = arcl::lower_ascii(p), lr = arcl::lower_ascii(root);
	if (lp.size() > lr.size() + 1 && lp.compare(0, lr.size(), lr) == 0 && lp[lr.size()] == '\\') return p;
	throw ToolFailure("path_denied", "path must be inside the server's working directory (" + root + "): " + path);
}

/* --------------------------------------------------------- common fields */

void add_status(Json& p) {
	bool running = arcl_mcp_is_running();
	if (!p.has("machine")) p.set("machine", jstr(MACHINE));
	if (!p.has("frame")) p.set("frame", jint(frame_now()));
	if (!p.has("state")) p.set("state", jstr(running ? "running" : "paused"));
	if (!p.has("running")) p.set("running", jbool(running));
}

/* ------------------------------------------------------------ breakpoints */

bool ranges_overlap(UINT32 left, UINT length, UINT32 right, UINT rightLength) {
	UINT64 lEnd = (UINT64)left + length, rEnd = (UINT64)right + rightLength;
	return (UINT64)left < rEnd && (UINT64)right < lEnd;
}
void record_breakpoint(const Breakpoint& bp, UINT32 pc, UINT32 address, UINT length, bool write) {
	if (break_hit.hit) return; /* the first hit of an instruction wins */
	break_hit.hit = true; break_hit.id = bp.id; break_hit.type = bp.type; break_hit.pc = pc;
	break_hit.address = address; break_hit.length = length; break_hit.write = write;
}
void check_execute_breakpoint() {
	UINT32 address = CS_BASE + CPU_EIP;
	for (size_t i = 0; i < breakpoints.size(); ++i)
		if (breakpoints[i].type == "exec" && ranges_overlap(address, 1, breakpoints[i].address, breakpoints[i].length)) {
			record_breakpoint(breakpoints[i], address, address, 0, false); return;
		}
}
/* Value of a watchpoint access, read after the instruction.  Only plain RAM
 * is read (conventional memory and extended memory below PHYS_LIMIT), so a
 * report never touches a device register. */
bool peek_value(UINT32 address, UINT length, UINT32* value) {
	if (length == 0 || length > 4) return false;
	bool conventional = (UINT64)address + length <= 0xa0000;
	bool extended = address >= 0x100000 && (UINT64)address + length <= PHYS_LIMIT;
	if (!conventional && !extended) return false;
	UINT32 v = 0;
	for (UINT i = 0; i < length; ++i) v |= (UINT32)memp_read8(address + i) << (8 * i);
	*value = v; return true;
}
Json break_json(const BreakHit& b) {
	Json out = Json::object();
	out.set("id", jint(b.id));
	out.set("type", jstr(b.type));
	out.set("pc", jstr(hex(b.pc, 8)));
	out.set("address", jstr(hex(b.address, 8)));
	out.set("size", jint(b.length));
	UINT32 value = 0;
	bool have = b.type != "exec" && peek_value(b.address, b.length, &value);
	out.set("value", have ? jstr(hex(value, (int)b.length * 2)) : Json::null());
	out.set("is_write", jbool(b.write));
	char d[256];
	if (b.type == "exec")
		sprintf_s(d, "execution breakpoint %d stopped before the instruction at linear 0x%08x", b.id, b.pc);
	else if (have)
		sprintf_s(d, "%s of 0x%0*x (%u byte%s) %s physical 0x%08x by the instruction at linear 0x%08x (watchpoint %d)",
			b.write ? "write" : "read", (int)b.length * 2, value, b.length, b.length == 1 ? "" : "s", b.write ? "to" : "from", b.address, b.pc, b.id);
	else
		sprintf_s(d, "%s of %u byte%s %s physical 0x%08x by the instruction at linear 0x%08x (watchpoint %d; value not read outside plain RAM)",
			b.write ? "write" : "read", b.length, b.length == 1 ? "" : "s", b.write ? "to" : "from", b.address, b.pc, b.id);
	out.set("description", jstr(d));
	return out;
}
Json breakpoint_json(const Breakpoint& bp) {
	Json o = Json::object();
	o.set("id", jint(bp.id)); o.set("type", jstr(bp.type)); o.set("address", jstr(hex(bp.address, 8))); o.set("length", jint(bp.length));
	return o;
}

/* Execute one instruction with exec breakpoints checked before it and
 * watchpoints armed while it runs.  Returns false when the CPU backend could
 * not step (HAXM, CPU reset request). */
bool debug_step(bool running, BOOL* frame_completed) {
	*frame_completed = FALSE;
	bool armed = !breakpoints.empty();
	if (armed && !skip_exec_check) { check_execute_breakpoint(); if (break_hit.hit) return true; }
	skip_exec_check = false;
	current_pc = CS_BASE + CPU_EIP;
	watch_execution = armed;
	BOOL ok = running ? arcl_mcp_execute_instruction_running(frame_completed) : arcl_mcp_execute_instruction(frame_completed);
	watch_execution = false;
	return ok != FALSE;
}
/* Finish an instruction-stepped frame left open by a mid-frame break, without
 * checking breakpoints (before a state is saved). */
void finish_debug_frame() {
	BOOL complete = FALSE;
	while (arcl_mcp_debug_frame_open() && !complete && arcl_mcp_execute_instruction(&complete)) {}
}

/* --------------------------------------------------------------- console */

/* PC-98 text VRAM: 2 bytes per cell from 0xA0000.  High byte 0: ANK code in
 * the low byte.  High byte non-zero: JIS kanji with low byte = JIS row - 0x20
 * and high byte = JIS column; it fills two cells unless its row is one of the
 * half-width rows 0x29-0x2b (see vram/maketext.c). */
std::vector<std::string> console_lines() {
	std::vector<std::string> lines;
	for (int row = 0; row < 25; ++row) {
		std::string sjis;
		for (int col = 0; col < 80; ++col) {
			UINT32 cell = 0xa0000 + (row * 80 + col) * 2;
			UINT lo = memp_read8(cell), hi = memp_read8(cell + 1);
			if (hi == 0) {
				if ((lo >= 0x20 && lo < 0x7f) || (lo >= 0xa1 && lo <= 0xdf)) sjis += (char)lo; else sjis += ' ';
				continue;
			}
			UINT rowcode = (lo & 0x7f) + 0x20, colcode = hi & 0x7f;
			bool half = (lo & 0x7f) >= 0x09 && (lo & 0x7f) <= 0x0b;
			if (rowcode >= 0x21 && rowcode <= 0x7e && colcode >= 0x21 && colcode <= 0x7e) {
				UINT code = jis2sjis((rowcode << 8) | colcode); sjis += (char)(code >> 8); sjis += (char)code;
			}
			else sjis += half ? " " : "  ";
			if (!half) ++col; /* the right half of a full-width character */
		}
		while (!sjis.empty() && sjis[sjis.size() - 1] == ' ') sjis.resize(sjis.size() - 1);
		UINT length = sjis.empty() ? 0 : codecnv_sjistoutf8(NULL, 0, sjis.data(), (UINT)sjis.size());
		std::string line(length, '\0');
		if (length) codecnv_sjistoutf8(&line[0], length, sjis.data(), (UINT)sjis.size());
		lines.push_back(line);
	}
	return lines;
}
std::string join_lines(const std::vector<std::string>& lines) {
	std::string out;
	for (size_t i = 0; i < lines.size(); ++i) { if (i) out += '\n'; out += lines[i]; }
	return out;
}
void put_console(Json& p) {
	std::vector<std::string> lines = console_lines();
	Json arr = Json::array();
	for (size_t i = 0; i < lines.size(); ++i) arr.push(jstr(lines[i]));
	p.set("cols", jint(80)); p.set("rows", jint(25));
	p.set("lines", arr); p.set("text", jstr(join_lines(lines)));
}
int count_occurrences(const std::string& text, const std::string& what) {
	int n = 0;
	for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + what.size())) ++n;
	return n;
}

/* ----------------------------------------------------------------- input */

void key_down(int code) { keystat_senddata((REG8)code); held_keys[code] = true; }
void key_up(int code) { keystat_senddata((REG8)(code | 0x80)); held_keys[code] = false; }
void release_all_input() {
	for (int key = 0; key < 128; ++key) { keystat_forcerelease((REG8)key); held_keys[key] = false; }
	keystat_setarcljoy(0);
	mouse_left = mouse_right = false; mouse_dx = mouse_dy = 0;
}
Json key_json(int code) { std::string n = arcl::key_name(code); return n.empty() ? jint(code) : jstr(n); }
/* `key`: a 12.6 name (case-insensitive) or, deprecated, a PC-98 scan code. */
int key_argument(const Args& a, const char* field) {
	const Json* v = a.raw(field);
	if (!v || v->is_null()) throw arcl::bad_argument(std::string("'") + field + "' is required");
	if (v->type == Json::NUM) {
		if (!v->is_int) throw arcl::wrong_type(field, "a key name or a scan code");
		if (v->i < 0 || v->i > 127) throw arcl::bad_argument("a numeric key must be a PC-98 scan code 0..127");
		return (int)v->i;
	}
	if (v->type != Json::STR) throw arcl::wrong_type(field, "a key name string");
	int code = arcl::key_code(v->s);
	if (code < 0) throw ToolFailure("unknown_key", "unknown PC-98 key name: " + v->s + " (see ARCL_MCP.md for the key table)");
	return code;
}
Json mouse_json() {
	Json m = Json::object();
	m.set("left", jbool(mouse_left)); m.set("right", jbool(mouse_right));
	m.set("pending_dx", jint(mouse_dx)); m.set("pending_dy", jint(mouse_dy));
	return m;
}
Json joypad_json() {
	Json arr = Json::array(); Json port = Json::object();
	port.set("port", jint(0)); port.set("held", arcl::pad_names(keystat_getarcljoy()));
	arr.push(port);
	return arr;
}

/* ASCII -> (scan code, shift) for arcl_type: the layout NP2 uses for its own
 * paste (np2.cpp createAsciiTo98KeyCodeList). */
int ascii_scan(unsigned char c, bool* shift) {
	static const int letters[] = {0x1d,0x2d,0x2b,0x1f,0x12,0x20,0x21,0x22,0x17,0x23,0x24,0x25,0x2f,0x2e,0x18,0x19,0x10,0x13,0x1e,0x14,0x16,0x2c,0x11,0x2a,0x15,0x29};
	static const char plain[] = "-^\\@[;:],./";
	static const char shifted[] = "=`|~{+*}<>?";
	static const int symbol_codes[] = {0x0b,0x0c,0x0d,0x1a,0x1b,0x26,0x27,0x28,0x30,0x31,0x32};
	static const char digit_shift[] = "!\"#$%&'()";
	*shift = false;
	if (c >= 'a' && c <= 'z') return letters[c - 'a'];
	if (c >= 'A' && c <= 'Z') { *shift = true; return letters[c - 'A']; }
	if (c >= '1' && c <= '9') return c - '0';
	if (c == '0') return 0x0a;
	for (int i = 0; i < 9; ++i) if (c == (unsigned char)digit_shift[i]) { *shift = true; return i + 1; }
	for (int i = 0; i < 11; ++i) {
		if (c == (unsigned char)plain[i]) return symbol_codes[i];
		if (c == (unsigned char)shifted[i]) { *shift = true; return symbol_codes[i]; }
	}
	switch (c) {
	case ' ': return 0x34;
	case '\r': case '\n': return 0x1c;
	case '\t': return 0x0f;
	case '_': *shift = true; return 0x33;
	default: return -1;
	}
}
struct TypeResult { UINT typed, dropped, frames; bool kanji; TypeResult() : typed(0), dropped(0), frames(0), kanji(false) {} };
UINT utf8_chars(const std::string& s) { UINT n = 0; for (size_t i = 0; i < s.size(); ++i) if (((unsigned char)s[i] & 0xc0) != 0x80) ++n; return n; }
/* 12.5: typed/dropped characters.  ASCII is pressed key by key, each held
 * `hold` frames.  Text with non-ASCII goes through NP2's Shift-JIS auto-key
 * queue when the Kanji-paste setting is on; without it the non-ASCII
 * characters are dropped.  Nothing is typed before the text is checked. */
TypeResult type_text(const std::string& text, UINT hold) {
	TypeResult r;
	bool ascii_only = true;
	for (size_t i = 0; i < text.size(); ++i) if ((unsigned char)text[i] >= 0x80) { ascii_only = false; break; }
	if (!ascii_only && np2oscfg.knjpaste) {
		if (!arcl_mcp_queue_utf8_text(text.c_str())) throw ToolFailure("busy", "the auto-key queue is busy or the text cannot be converted to Shift-JIS");
		/* A program that reads no keys would keep us here: once the queue has not
		 * moved for a while, the rest of the text is dropped. */
		const UINT STUCK = 600;
		LONG before = frame_now(); UINT guard = 0, still = 0; int at = arcl_mcp_utf8_text_progress();
		while (arcl_mcp_utf8_text_pending() && guard < 36000 && still < STUCK) {
			arcl_mcp_execute_frames(1); ++guard; ++still;
			if (arcl_mcp_utf8_text_progress() != at) { at = arcl_mcp_utf8_text_progress(); still = 0; }
		}
		if (arcl_mcp_utf8_text_pending()) r.dropped = arcl_mcp_utf8_text_cancel();
		arcl_mcp_execute_frames(2); /* let the keyboard controller drain */
		r.frames = (UINT)(frame_now() - before); r.typed = utf8_chars(text); r.kanji = true;
		r.typed -= r.dropped < r.typed ? r.dropped : r.typed;
		return r;
	}
	struct Stroke { int code; bool shift; };
	std::vector<Stroke> plan;
	for (size_t i = 0; i < text.size(); ++i) {
		unsigned char c = (unsigned char)text[i];
		if (c >= 0x80) { if ((c & 0xc0) != 0x80) ++r.dropped; continue; }
		if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') continue; /* CR LF = one RETURN */
		Stroke s; s.code = ascii_scan(c, &s.shift);
		if (s.code < 0) { ++r.dropped; continue; }
		plan.push_back(s);
	}
	if ((UINT64)plan.size() * hold > 36000) throw ToolFailure("limit_exceeded", "characters x frames exceeds 36000 frames");
	LONG before = frame_now();
	for (size_t i = 0; i < plan.size(); ++i) {
		if (plan[i].shift) keystat_senddata(0x70);
		keystat_senddata((REG8)plan[i].code);
		arcl_mcp_execute_frames(hold);
		keystat_senddata((REG8)(plan[i].code | 0x80));
		if (plan[i].shift) keystat_senddata(0xf0);
		++r.typed;
	}
	r.frames = (UINT)(frame_now() - before);
	return r;
}

/* ------------------------------------------------------------ save states */

std::string slot_path(const char* dir, const std::string& slot) { return folder(dir) + "\\" + slot + ".state"; }

/* ARCL-side state kept next to a state file (<file>.arcl): the frame counter
 * and the input ARCL holds, so a load gives back the same frame number. */
void write_sidecar(const std::string& path) {
	Json s = Json::object();
	s.set("frame", jint(frame_now()));
	Json keys = Json::array(); for (int i = 0; i < 128; ++i) if (held_keys[i]) keys.push(jint(i));
	s.set("keys", keys); s.set("joypad", jint(keystat_getarcljoy()));
	s.set("mouse_buttons", jint((mouse_left ? 1 : 0) | (mouse_right ? 2 : 0)));
	s.set("mouse_dx", jint(mouse_dx)); s.set("mouse_dy", jint(mouse_dy));
	std::string text = arcl::json_dump(s);
	HANDLE h = CreateFile(oem_path(path + ".arcl").c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE) return;
	DWORD put = 0; WriteFile(h, text.data(), (DWORD)text.size(), &put, NULL); CloseHandle(h);
}
void read_sidecar(const std::string& path) {
	for (int i = 0; i < 128; ++i) held_keys[i] = false;
	HANDLE h = CreateFile(oem_path(path + ".arcl").c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE) return;
	char buffer[4096]; DWORD got = 0; BOOL ok = ReadFile(h, buffer, sizeof(buffer) - 1, &got, NULL); CloseHandle(h);
	if (!ok) return;
	Json s; if (!arcl::json_parse(std::string(buffer, got), &s, NULL) || !s.is_object()) return;
	const Json* f = s.get("frame"); if (f && f->is_int) InterlockedExchange(&frame_number, (LONG)f->i);
	const Json* k = s.get("keys");
	if (k && k->type == Json::ARR) {
		for (size_t i = 0; i < k->arr.size(); ++i) { if (k->arr[i].is_int && k->arr[i].i >= 0 && k->arr[i].i < 128) held_keys[k->arr[i].i] = true; }
	}
	const Json* j = s.get("joypad"); if (j && j->is_int) keystat_setarcljoy((REG8)j->i);
	const Json* b = s.get("mouse_buttons"); if (b && b->is_int) { mouse_left = (b->i & 1) != 0; mouse_right = (b->i & 2) != 0; }
	const Json* dx = s.get("mouse_dx"); if (dx && dx->is_int) mouse_dx = (long)dx->i;
	const Json* dy = s.get("mouse_dy"); if (dy && dy->is_int) mouse_dy = (long)dy->i;
}
/* <file>.arcl.pic: "ARCLPIC1", width, height (little-endian 32-bit), RGB. */
void write_picture(const std::string& path) {
	std::vector<UINT8> rgb; int w = 0, h = 0;
	if (loaded_frame == frame_now() && !loaded_rgb.empty()) { rgb = loaded_rgb; w = loaded_w; h = loaded_h; }
	else if (!capture_rgb(rgb, &w, &h)) return;
	std::vector<UINT8> data(16);
	memcpy(&data[0], "ARCLPIC1", 8);
	for (int i = 0; i < 4; ++i) { data[8 + i] = (UINT8)(w >> (8 * i)); data[12 + i] = (UINT8)(h >> (8 * i)); }
	data.insert(data.end(), rgb.begin(), rgb.end());
	HANDLE f = CreateFile(oem_path(path + ".arcl.pic").c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE) return;
	DWORD put = 0; WriteFile(f, &data[0], (DWORD)data.size(), &put, NULL); CloseHandle(f);
}
void read_picture(const std::string& path) {
	loaded_rgb.clear(); loaded_frame = -1;
	HANDLE f = CreateFile(oem_path(path + ".arcl.pic").c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	if (f == INVALID_HANDLE_VALUE) return;
	UINT8 head[16]; DWORD got = 0;
	if (ReadFile(f, head, 16, &got, NULL) && got == 16 && memcmp(head, "ARCLPIC1", 8) == 0) {
		int w = 0, h = 0;
		for (int i = 0; i < 4; ++i) { w |= head[8 + i] << (8 * i); h |= head[12 + i] << (8 * i); }
		if (w > 0 && h > 0 && w <= 4096 && h <= 4096) {
			std::vector<UINT8> rgb((size_t)w * h * 3);
			if (ReadFile(f, &rgb[0], (DWORD)rgb.size(), &got, NULL) && got == rgb.size()) {
				loaded_rgb.swap(rgb); loaded_w = w; loaded_h = h; loaded_frame = frame_now();
			}
		}
	}
	CloseHandle(f);
}
void save_state_file(const std::string& path) {
	finish_debug_frame(); /* states are always taken at a frame boundary */
	if (statsave_save(oem_path(path).c_str()) != STATFLAG_SUCCESS) throw ToolFailure("internal", "could not save the state to " + path);
	write_sidecar(path);
	write_picture(path);
}
int load_state_file(const std::string& path) {
	if (!file_exists(path)) throw ToolFailure("not_found", "no saved state at " + path);
	arcl_mcp_discard_debug_frame();
	int rc = statsave_load(oem_path(path).c_str());
	if (rc < 0) throw ToolFailure("internal", "could not load the state from " + path);
	read_sidecar(path);
	read_picture(path);
	clear_rewind_history();
	free_run_break = BreakHit();
	return rc;
}

/* ---------------------------------------------------------------- rewind */

void discard_rewind_entry(const RewindEntry& entry) { DeleteFile(oem_path(entry.path).c_str()); }
void clear_rewind_history() { while (!rewind_history.empty()) { discard_rewind_entry(rewind_history.front()); rewind_history.pop_front(); } }
void capture_rewind_frame() {
	if (!server_running || rewind_loading || rewind_capacity == 0) return;
	LONG frame = frame_now();
	while (!rewind_history.empty() && rewind_history.back().frame >= frame) { discard_rewind_entry(rewind_history.back()); rewind_history.pop_back(); }
	char slot[48]; sprintf_s(slot, "frame-%010ld", frame);
	RewindEntry entry = {}; entry.frame = frame; entry.path = slot_path("arcl-rewind", slot);
	if (statsave_save(oem_path(entry.path).c_str()) != STATFLAG_SUCCESS) return;
	memcpy(entry.keys, held_keys, sizeof(entry.keys)); entry.mouse_x = mouseif.x; entry.mouse_y = mouseif.y; entry.mouse_buttons = mouseif.b; entry.joypad = keystat_getarcljoy();
	entry.mouse_left = mouse_left; entry.mouse_right = mouse_right; entry.mouse_dx = mouse_dx; entry.mouse_dy = mouse_dy;
	rewind_history.push_back(entry);
	while (rewind_history.size() > rewind_capacity) { discard_rewind_entry(rewind_history.front()); rewind_history.pop_front(); }
}
void put_rewind_status(Json& p) {
	LONG oldest = rewind_history.empty() ? frame_now() : rewind_history.front().frame;
	p.set("entries", jint((long long)rewind_history.size()));
	p.set("capacity", jint((long long)rewind_capacity));
	p.set("oldest_frame", jint(oldest));
	p.set("mcp_frames_only", jbool(true));
}
bool rewind_frames(UINT requested, UINT* restored) {
	LONG current = frame_now(), target = current - (LONG)requested;
	if (rewind_history.empty() || target < rewind_history.front().frame) return false;
	size_t selected = rewind_history.size() - 1;
	while (selected > 0 && rewind_history[selected].frame > target) --selected;
	RewindEntry entry = rewind_history[selected];
	arcl_mcp_discard_debug_frame();
	rewind_loading = true; int rc = statsave_load(oem_path(entry.path).c_str()); rewind_loading = false;
	if (rc < 0) return false;
	memcpy(held_keys, entry.keys, sizeof(held_keys)); mouseif.x = entry.mouse_x; mouseif.y = entry.mouse_y; mouseif.b = entry.mouse_buttons; keystat_setarcljoy(entry.joypad);
	mouse_left = entry.mouse_left; mouse_right = entry.mouse_right; mouse_dx = entry.mouse_dx; mouse_dy = entry.mouse_dy;
	InterlockedExchange(&frame_number, entry.frame);
	loaded_frame = -1; /* no picture is kept per rewind entry; the next frame redraws */
	while (rewind_history.size() > selected + 1) { discard_rewind_entry(rewind_history.back()); rewind_history.pop_back(); }
	*restored = (UINT)(current - entry.frame); return true;
}

/* ------------------------------------------------------------ paths, I/O */

std::basic_string<OEMCHAR> oem_path(const std::string& utf8) {
#if defined(_UNICODE)
	const int length = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, NULL, 0);
	std::basic_string<OEMCHAR> result;
	if (length > 0) {
		result.assign(length, 0);
		MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, &result[0], length);
		result.resize(length - 1);
	}
	return result;
#else
	return utf8;
#endif
}
std::string utf8_text(const OEMCHAR* native) {
#if defined(_UNICODE)
	if (!native || !native[0]) return std::string();
	int length = WideCharToMultiByte(CP_UTF8, 0, native, -1, NULL, 0, NULL, NULL); if (length < 2) return std::string();
	std::string result(length, 0); WideCharToMultiByte(CP_UTF8, 0, native, -1, &result[0], length, NULL, NULL); result.resize(length - 1); return result;
#else
	return native ? native : "";
#endif
}
bool file_write_all(const std::string& path, const std::vector<UINT8>& data) {
	HANDLE h = CreateFile(oem_path(path).c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL); if (h == INVALID_HANDLE_VALUE) return false;
	DWORD put = 0; bool ok = WriteFile(h, data.data(), (DWORD)data.size(), &put, NULL) != FALSE && put == data.size(); CloseHandle(h); return ok;
}

/* ------------------------------------------------------------ screenshot */

/* Current frame as 24-bit RGB through scrnsave (text and graphics as shown). */
bool capture_rgb(std::vector<UINT8>& rgb, int* width, int* height) {
	SCRNSAVE ss = scrnsave_create();
	if (!ss) return false;
	BMPFILE bf; BMPINFO bi; UINT8* pal = NULL; UINT8* pix = NULL;
	BRESULT rc = scrnsave_getbmp(ss, &bf, &bi, &pal, &pix, SCRNSAVE_AUTO);
	scrnsave_destroy(ss);
	if (rc != SUCCESS || !pix) { if (pal) free(pal); if (pix) free(pix); return false; }
	int w = (int)LOADINTELDWORD(bi.biWidth), h = (int)LOADINTELDWORD(bi.biHeight), bpp = (int)LOADINTELWORD(bi.biBitCount);
	UINT stride = bmpdata_getalign(&bi);
	bool ok = w > 0 && h > 0 && (bpp == 1 || bpp == 4 || bpp == 8 || bpp == 24) && (bpp == 24 || pal);
	if (ok) {
		rgb.assign((size_t)w * h * 3, 0);
		for (int y = 0; y < h; ++y) {
			const UINT8* row = pix + (size_t)(h - 1 - y) * stride; /* BMP rows are bottom-up */
			UINT8* dst = &rgb[(size_t)y * w * 3];
			for (int x = 0; x < w; ++x) {
				UINT8 r, g, b;
				if (bpp == 24) { b = row[x * 3]; g = row[x * 3 + 1]; r = row[x * 3 + 2]; }
				else {
					UINT idx;
					if (bpp == 1) idx = (row[x >> 3] & (0x80 >> (x & 7))) ? 1 : 0;
					else if (bpp == 4) idx = (x & 1) ? (row[x >> 1] & 0x0f) : (row[x >> 1] >> 4);
					else idx = row[x];
					b = pal[idx * 4]; g = pal[idx * 4 + 1]; r = pal[idx * 4 + 2];
				}
				dst[x * 3] = r; dst[x * 3 + 1] = g; dst[x * 3 + 2] = b;
			}
		}
		*width = w; *height = h;
	}
	if (pal) free(pal);
	free(pix);
	return ok;
}

/* ------------------------------------------------------------------ tools */

typedef void (*ToolFn)(const Args&, ToolResult&);
enum { LAYER_CONTROL = 0, LAYER_L0 = arcl::LAYER_BIT_L0, LAYER_L1 = arcl::LAYER_BIT_L1, LAYER_L2 = arcl::LAYER_BIT_L2, LAYER_L3 = arcl::LAYER_BIT_L3, LAYER_L4 = arcl::LAYER_BIT_L4 };
bool layer_on(int layer) { return layer == LAYER_CONTROL || (layer_mask & layer) != 0; }

void tool_status(const Args&, ToolResult& r) {
	Json& p = r.payload;
	p.set("arcl_spec", jstr("0.6"));
	Json server = Json::object(); server.set("name", jstr(SERVER_NAME)); server.set("version", jstr(SERVER_VERSION)); p.set("server", server);
	p.set("layers", arcl::layer_names(layer_mask));
	p.set("fps", Json::number(gdc.vclock ? gdc.vclock / 10.0 : 56.4)); /* gdc.vclock = vertical rate in 0.1 Hz */
	Json screen = Json::object(); screen.set("width", jint(dsync.scrnxmax)); screen.set("height", jint(dsync.scrnymax)); p.set("screen", screen);
	Json features = Json::array();
	const char* names[] = {"named_states", "state_paths", "audio", "exact_break", "watchpoints", "step", "free_run_break", "rewind", "snapshots"};
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) features.push(jstr(names[i]));
	p.set("features", features);
	p.set("mid_frame", jbool(arcl_mcp_debug_frame_open() != FALSE));
	if (free_run_break.hit) { p.set("stop_reason", jstr("breakpoint")); p.set("break", break_json(free_run_break)); }
}

/* arcl_run's loop; fills frames_used, stop_reason and break/matched_line. */
void run_frames_tool(long long n, const std::string& match, bool until_break, Json& p) {
	LONG start = frame_now();
	break_hit = BreakHit(); free_run_break = BreakHit(); skip_exec_check = true;
	/* 12.3: only text that appears after the call matches */
	int baseline = match.empty() ? 0 : count_occurrences(join_lines(console_lines()), match);
	const char* reason = "frames";
	while (frame_now() - start < n) {
		if (until_break && !breakpoints.empty()) {
			BOOL complete = FALSE; bool stopped = false;
			while (!complete) {
				if (!debug_step(false, &complete)) { stopped = true; break; }
				if (break_hit.hit) break;
			}
			if (stopped) {
				if (frame_now() == start) throw ToolFailure("unsupported", "instruction stepping is unavailable with the current CPU backend (needed for until_break)");
				reason = "stopped"; break;
			}
			if (break_hit.hit) { reason = "breakpoint"; break; }
		}
		else {
			LONG before = frame_now();
			arcl_mcp_execute_frames(1);
			if (frame_now() == before) { reason = "stopped"; break; }
		}
		if (!match.empty()) {
			std::vector<std::string> lines = console_lines();
			int now = count_occurrences(join_lines(lines), match);
			if (now > baseline) {
				reason = "text_match";
				for (size_t i = lines.size(); i-- > 0;) if (lines[i].find(match) != std::string::npos) { p.set("matched_line", jstr(lines[i])); break; }
				break;
			}
			if (now < baseline) baseline = now; /* old text scrolled away */
		}
	}
	p.set("frames_used", jint(frame_now() - start));
	p.set("stop_reason", jstr(reason));
	if (break_hit.hit) p.set("break", break_json(break_hit));
}
void tool_run(const Args& a, ToolResult& r) {
	long long n = a.integer_req("frames", 1, 36000);
	std::string match = a.string("text_match", "");
	if (match.size() > 256) throw arcl::bad_argument("text_match must be at most 256 bytes");
	bool until_break = a.boolean("until_break", false);
	if (!match.empty() && !layer_on(LAYER_L1)) throw ToolFailure("layer_disabled", "text_match needs layer l1 (--mcp-layers)");
	if (until_break && !layer_on(LAYER_L2)) throw ToolFailure("layer_disabled", "until_break needs layer l2 (--mcp-layers)");
	run_frames_tool(n, match, until_break, r.payload);
}
void tool_pause(const Args&, ToolResult& r) {
	arcl_mcp_set_paused(TRUE);
	if (free_run_break.hit) { r.payload.set("stop_reason", jstr("breakpoint")); r.payload.set("break", break_json(free_run_break)); }
}
void tool_resume(const Args&, ToolResult&) {
	free_run_break = BreakHit(); break_hit = BreakHit(); skip_exec_check = true;
	arcl_mcp_set_paused(FALSE);
}
void tool_reset(const Args&, ToolResult& r) {
	arcl_mcp_discard_debug_frame();
	pccore_reset();
	for (int i = 0; i < 128; ++i) held_keys[i] = false;
	keystat_setarcljoy(0); mouse_left = mouse_right = false; mouse_dx = mouse_dy = 0;
	clear_rewind_history(); free_run_break = BreakHit(); loaded_frame = -1;
	r.payload.set("reset", jbool(true));
}
/* 12.9: exactly one of slot (a name) or path (a file below the working
 * directory). */
std::string state_target(const Args& a, const char* dir, Json& p) {
	std::string slot, path;
	bool has_slot = a.string_opt("slot", &slot), has_path = a.string_opt("path", &path);
	if (has_slot == has_path) throw arcl::bad_argument("give exactly one of slot (a name) or path");
	if (has_slot) {
		if (!arcl::valid_slot_name(slot)) throw arcl::bad_argument("slot must be 1..64 characters of A-Z a-z 0-9 _ -: " + slot);
		p.set("slot", jstr(slot));
		path = slot_path(dir, slot);
	}
	else path = allowed_path(path);
	p.set("path", jstr(path));
	return path;
}
void tool_save_state(const Args& a, ToolResult& r) {
	std::string path = state_target(a, "arcl-states", r.payload);
	save_state_file(path);
	r.payload.set("bytes", jint((long long)file_size(path)));
}
void tool_load_state(const Args& a, ToolResult& r) {
	std::string path = state_target(a, "arcl-states", r.payload);
	int rc = load_state_file(path);
	if (rc) r.payload.set("load_flags", jint(rc)); /* statsave warnings, e.g. a changed disk image */
}

void tool_key(const Args& a, ToolResult& r) {
	int code = key_argument(a, "key");
	std::string action = a.string_req("action");
	long long frames = a.integer("frames", 1, 1, 36000);
	Json& p = r.payload;
	p.set("key", key_json(code)); p.set("action", jstr(action));
	if (action == "press") { if (!held_keys[code]) key_down(code); }
	else if (action == "release") key_up(code);
	else if (action == "tap") {
		LONG before = frame_now();
		key_down(code); arcl_mcp_execute_frames((UINT)frames); key_up(code);
		p.set("frames_used", jint(frame_now() - before)); p.set("stop_reason", jstr("frames"));
	}
	else throw arcl::bad_argument("action must be press, release or tap");
}
void tool_type(const Args& a, ToolResult& r) {
	std::string text = a.string_req("text");
	if (text.size() > 65536) throw ToolFailure("limit_exceeded", "text must be at most 65536 bytes");
	long long hold = a.integer("frames", 1, 1, 3600);
	TypeResult t = type_text(text, (UINT)hold);
	Json& p = r.payload;
	p.set("typed", jint(t.typed)); p.set("dropped", jint(t.dropped));
	p.set("frames_used", jint(t.frames));
	if (t.frames) p.set("stop_reason", jstr("frames"));
	if (t.kanji) p.set("method", jstr("kanji_paste"));
	if (t.kanji && t.dropped) p.set("note", jstr("the program stopped taking keys, so the rest of the text was dropped"));
	else if (t.dropped) p.set("note", jstr("characters without a PC-98 key were dropped; non-ASCII text needs the Kanji-paste (knjpaste) setting"));
}
void tool_mouse(const Args& a, ToolResult& r) {
	Json& p = r.payload;
	std::string action;
	if (!a.string_opt("action", &action)) {
		/* deprecated {x, y, buttons}: x/y always acted as a relative move; buttons bit0 = left, bit1 = right */
		if (!a.has("x") && !a.has("y") && !a.has("buttons")) throw arcl::bad_argument("'action' is required (move, press, release or tap)");
		mouse_dx += (long)a.integer("x", 0, -32768, 32767); mouse_dy += (long)a.integer("y", 0, -32768, 32767);
		if (a.has("buttons")) { long long b = a.integer("buttons", 0, 0, 7); mouse_left = (b & 1) != 0; mouse_right = (b & 2) != 0; }
		p.set("action", jstr("move")); p.set("deprecated_form", jbool(true)); p.set("mouse", mouse_json());
		return;
	}
	p.set("action", jstr(action));
	if (action == "move") {
		long long dx = a.integer("dx", 0, -32768, 32767), dy = a.integer("dy", 0, -32768, 32767);
		mouse_dx += (long)dx; mouse_dy += (long)dy;
		p.set("dx", jint(dx)); p.set("dy", jint(dy));
	}
	else if (action == "press" || action == "release" || action == "tap") {
		std::string button = arcl::lower_ascii(a.string("button", "left"));
		if (button != "left" && button != "right") throw arcl::bad_argument("button must be left or right");
		bool* state = button == "left" ? &mouse_left : &mouse_right;
		p.set("button", jstr(button));
		if (action == "press") *state = true;
		else if (action == "release") *state = false;
		else {
			long long frames = a.integer("frames", 1, 1, 36000);
			LONG before = frame_now();
			*state = true; arcl_mcp_execute_frames((UINT)frames); *state = false;
			p.set("frames_used", jint(frame_now() - before)); p.set("stop_reason", jstr("frames"));
		}
	}
	else throw arcl::bad_argument("action must be move, press, release or tap");
	p.set("mouse", mouse_json());
}
void tool_joypad(const Args& a, ToolResult& r) {
	Json& p = r.payload;
	long long port = a.integer("port", 0, 0, 255);
	if (port != 0) throw arcl::bad_argument("the PC-98 ARCL joystick has one port: 0");
	if (!a.has("button") && a.has("held")) { /* deprecated bitmask form */
		keystat_setarcljoy((REG8)a.integer("held", 0, 0, 63));
		p.set("port", jint(0)); p.set("deprecated_form", jbool(true)); p.set("joypad", joypad_json());
		return;
	}
	std::string button = a.string_req("button");
	int bit = arcl::pad_bit(button);
	if (bit < 0) throw ToolFailure("unknown_key", "unknown joypad button: " + button + " (up down left right a b)");
	std::string action = a.string_req("action");
	long long frames = a.integer("frames", 1, 1, 36000);
	p.set("port", jint(0)); p.set("button", arcl::pad_names(bit).arr[0]); p.set("action", jstr(action));
	REG8 held = keystat_getarcljoy();
	if (action == "press") keystat_setarcljoy((REG8)(held | bit));
	else if (action == "release") keystat_setarcljoy((REG8)(held & ~bit));
	else if (action == "tap") {
		LONG before = frame_now();
		keystat_setarcljoy((REG8)(held | bit)); arcl_mcp_execute_frames((UINT)frames); keystat_setarcljoy((REG8)(keystat_getarcljoy() & ~bit));
		p.set("frames_used", jint(frame_now() - before)); p.set("stop_reason", jstr("frames"));
	}
	else throw arcl::bad_argument("action must be press, release or tap");
	p.set("joypad", joypad_json());
}
void tool_input_state(const Args&, ToolResult& r) {
	Json keys = Json::array();
	for (int i = 0; i < 128; ++i) if (held_keys[i]) keys.push(key_json(i));
	r.payload.set("keys", keys);
	r.payload.set("joypad", joypad_json());
	r.payload.set("mouse", mouse_json());
}
void tool_clear_input(const Args&, ToolResult& r) { release_all_input(); r.payload.set("cleared", jbool(true)); }

void tool_screenshot(const Args& a, ToolResult& r) {
	long long x = a.integer("x", 0, 0, 8191), y = a.integer("y", 0, 0, 8191);
	long long w = a.integer("w", 0, 0, 8192), h = a.integer("h", 0, 0, 8192);
	long long scale = a.integer("scale", 1, 1, 16);
	long long grid = a.interval("grid", 8, 8192); bool inl = a.boolean("inline", true);
	std::string path; bool save = a.string_opt("path", &path);
	if (save) path = allowed_path(path);
	std::vector<UINT8> rgb; int sw = 0, sh = 0;
	bool from_state = loaded_frame == frame_now() && !loaded_rgb.empty();
	if (from_state) { rgb = loaded_rgb; sw = loaded_w; sh = loaded_h; }
	else if (!capture_rgb(rgb, &sw, &sh)) throw ToolFailure("internal", "could not capture the current frame");
	if (w == 0) w = sw - x;
	if (h == 0) h = sh - y;
	if (x >= sw || y >= sh || w < 1 || h < 1 || x + w > sw || y + h > sh) {
		char m[160]; sprintf_s(m, "crop %lldx%lld at (%lld,%lld) is outside the %dx%d frame", w, h, x, y, sw, sh);
		throw arcl::bad_argument(m);
	}
	long long ow = w * scale, oh = h * scale;
	if (ow * oh > 4000000) throw ToolFailure("limit_exceeded", "output would exceed 4,000,000 pixels; crop or reduce scale");
	std::vector<UINT8> out((size_t)(ow * oh * 3));
	for (long long oy = 0; oy < oh; ++oy) {
		const UINT8* src = &rgb[(size_t)((y + oy / scale) * sw) * 3];
		UINT8* dst = &out[(size_t)(oy * ow) * 3];
		for (long long ox = 0; ox < ow; ++ox) {
			const UINT8* s = src + (size_t)(x + ox / scale) * 3;
			if (grid > 0 && scale >= 2 && (ox % (grid * scale) == 0 || oy % (grid * scale) == 0)) { dst[ox * 3] = dst[ox * 3 + 1] = dst[ox * 3 + 2] = 0; }
			else { dst[ox * 3] = s[0]; dst[ox * 3 + 1] = s[1]; dst[ox * 3 + 2] = s[2]; }
		}
	}
	std::vector<unsigned char> png = arcl::png_encode_rgb(&out[0], (int)ow, (int)oh);
	Json& p = r.payload;
	p.set("source_width", jint(sw)); p.set("source_height", jint(sh));
	p.set("x", jint(x)); p.set("y", jint(y)); p.set("w", jint(w)); p.set("h", jint(h));
	p.set("scale", jint(scale)); p.set("width", jint(ow)); p.set("height", jint(oh));
	p.set("format", jstr("png")); p.set("bytes", jint((long long)png.size()));
	if (from_state) p.set("picture", jstr("saved_with_state")); /* no frame has run since the load */
	if (save) {
		if (!file_write_all(path, png)) throw ToolFailure("internal", "could not write " + path);
		p.set("path", jstr(path));
	}
	if (inl) { arcl::Image img; img.mime = "image/png"; img.data_base64 = arcl::base64(&png[0], png.size()); r.images.push_back(img); }
}

void tool_audio_record(const Args& a, ToolResult& r) {
	long long frames = a.integer_req("frames", 1, 36000);
	long long threshold = a.integer("silence_threshold", 0, 0, 32767);
	std::string name = a.string("path", "");
	if (name.empty()) { char generated[64]; sprintf_s(generated, "record-%ld.wav", frame_now()); name = generated; }
	if (name.size() < 4 || arcl::lower_ascii(name.substr(name.size() - 4)) != ".wav") name += ".wav";
	if (name.size() > 80) throw arcl::bad_argument("path must be a simple .wav file name of at most 80 characters");
	for (size_t i = 0; i < name.size(); ++i) {
		char c = name[i];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
			throw ToolFailure("path_denied", "path must be a simple .wav file name (letters, digits, _ - .); files go to arcl-audio/");
	}
	std::string path = folder("arcl-audio") + "\\" + name;
	audio_stats = AudioStats(); audio_stats.threshold = (UINT)threshold; audio_stats.active = true;
	if (sound_recstart(oem_path(path).c_str()) != SUCCESS) { audio_stats.active = false; throw ToolFailure("unsupported", "could not start WAV recording; sound output is unavailable"); }
	LONG before = frame_now();
	arcl_mcp_execute_frames((UINT)frames);
	sound_recstop();
	audio_stats.active = false;
	Json& p = r.payload;
	double rms = audio_stats.frames ? sqrt((double)audio_stats.sum_squares / (double)(audio_stats.frames * 2)) : 0.0;
	p.set("frames_used", jint(frame_now() - before)); p.set("stop_reason", jstr("frames"));
	p.set("peak", jint(audio_stats.peak));
	p.set("rms", Json::number(floor(rms * 1000.0 + 0.5) / 1000.0));
	p.set("silent", jbool(audio_stats.first_non_silent < 0));
	p.set("first_sound_sample", audio_stats.first_non_silent < 0 ? Json::null() : jint(audio_stats.first_non_silent));
	p.set("rate", jint(soundcfg.rate)); p.set("channels", jint(2));
	p.set("samples", jint((long long)audio_stats.frames)); /* sample frames (one per stereo pair) */
	p.set("silence_threshold", jint(threshold));
	p.set("path", jstr(path)); p.set("bytes", jint((long long)file_size(path)));
}

void tool_console_read(const Args&, ToolResult& r) { r.payload.set("encoding", jstr("UTF-8")); put_console(r.payload); }
void tool_host_dir(const Args&, ToolResult& r) {
	if (!np2cfg.hdrvenable || !np2cfg.hdrvroot[0]) throw ToolFailure("unsupported", "the Neko Project host drive is not enabled or has no root");
	std::basic_string<OEMCHAR> pattern(np2cfg.hdrvroot);
	if (pattern[pattern.size() - 1] != OEMTEXT('\\') && pattern[pattern.size() - 1] != OEMTEXT('/')) pattern += OEMTEXT("\\");
	pattern += OEMTEXT("*");
	WIN32_FIND_DATA data; HANDLE find = FindFirstFile(pattern.c_str(), &data);
	if (find == INVALID_HANDLE_VALUE) throw ToolFailure("not_found", "the host-drive root cannot be listed");
	Json entries = Json::array(); UINT count = 0;
	do {
		if (!lstrcmp(data.cFileName, OEMTEXT(".")) || !lstrcmp(data.cFileName, OEMTEXT(".."))) continue;
		if (count++ >= 256) break;
		Json e = Json::object(); bool dir = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
		e.set("name", jstr(utf8_text(data.cFileName))); e.set("is_dir", jbool(dir)); e.set("directory", jbool(dir));
		e.set("size", jint((long long)(((UINT64)data.nFileSizeHigh << 32) | data.nFileSizeLow)));
		entries.push(e);
	} while (FindNextFile(find, &data));
	FindClose(find);
	r.payload.set("root", jstr(utf8_text(np2cfg.hdrvroot))); r.payload.set("entries", entries); r.payload.set("truncated", jbool(count > 256));
}
void tool_command(const Args& a, ToolResult& r) {
	std::string command = a.string_req("command");
	long long frames = a.integer("frames", 120, 1, 36000);
	if (command.empty() || command.size() > 32768) throw arcl::bad_argument("command must be 1..32768 bytes");
	LONG before = frame_now();
	TypeResult t = type_text(command, 1);
	type_text("\r", 1);
	arcl_mcp_execute_frames((UINT)frames);
	Json& p = r.payload;
	p.set("command", jstr(command)); p.set("typed", jint(t.typed)); p.set("dropped", jint(t.dropped));
	put_console(p);
	p.set("frames_used", jint(frame_now() - before)); p.set("stop_reason", jstr("frames"));
}
void put_mount_list(Json& p) {
	Json fl = Json::array(), hd = Json::array();
	for (int i = 0; i < 4; ++i) {
		Json d = Json::object(); bool attached = fddfile[i].fname[0] != 0;
		d.set("drive", jint(i)); d.set("attached", jbool(attached)); d.set("read_only", jbool((fddfile[i].ro || fddfile[i].protect) != 0));
		if (attached) d.set("path", jstr(utf8_text(fddfile[i].fname)));
		fl.push(d);
	}
	for (int i = 0; i < 4; ++i) {
		Json d = Json::object(); const OEMCHAR* path = diskdrv_getsxsi((REG8)i); bool attached = path && path[0];
		d.set("drive", jint(i)); d.set("attached", jbool(attached));
		if (attached) d.set("path", jstr(utf8_text(path)));
		hd.push(d);
	}
	p.set("floppy", fl); p.set("hdd", hd);
}
void tool_mount(const Args& a, ToolResult& r) {
	std::string action = a.string_req("action");
	Json& p = r.payload;
	p.set("action", jstr(action));
	if (action != "list") {
		std::string kind = a.string_req("kind");
		long long drive = a.integer("drive", 0, 0, 3);
		if (kind != "floppy" && kind != "hdd") throw arcl::bad_argument("kind must be floppy or hdd");
		if (action == "insert") {
			std::string path = a.string_req("path");
			std::basic_string<OEMCHAR> native = oem_path(path);
			if (kind == "floppy") diskdrv_readyfdd((REG8)drive, native.c_str(), a.boolean("read_only", false) ? 1 : 0);
			else diskdrv_setsxsi((REG8)drive, native.c_str());
		}
		else if (action == "eject") { if (kind == "floppy") fdd_eject((REG8)drive); else diskdrv_setsxsi((REG8)drive, NULL); }
		else throw arcl::bad_argument("action must be insert, eject or list");
	}
	put_mount_list(p);
}

/* ARCL v0.6 12.4: register values are "0x..." lower-case strings like
 * addresses; arcl_write_registers takes an integer or a hex string. */
void put_registers(Json& p) {
	p.set("eax", jstr(hex(CPU_EAX, 8))); p.set("ebx", jstr(hex(CPU_EBX, 8))); p.set("ecx", jstr(hex(CPU_ECX, 8))); p.set("edx", jstr(hex(CPU_EDX, 8)));
	p.set("esi", jstr(hex(CPU_ESI, 8))); p.set("edi", jstr(hex(CPU_EDI, 8))); p.set("ebp", jstr(hex(CPU_EBP, 8))); p.set("esp", jstr(hex(CPU_ESP, 8)));
	p.set("eip", jstr(hex(CPU_EIP, 8)));
	p.set("cs", jstr(hex(CPU_CS, 4))); p.set("ds", jstr(hex(CPU_DS, 4))); p.set("es", jstr(hex(CPU_ES, 4))); p.set("ss", jstr(hex(CPU_SS, 4)));
	p.set("fs", jstr(hex(CPU_FS, 4))); p.set("gs", jstr(hex(CPU_GS, 4)));
	p.set("eflags", jstr(hex(CPU_EFLAG, 8)));
	p.set("pc", jstr(hex((UINT32)(CS_BASE + CPU_EIP), 8))); /* linear: CS base + EIP */
}
void tool_registers(const Args&, ToolResult& r) { put_registers(r.payload); }
void tool_write_registers(const Args& a, ToolResult& r) {
	unsigned long long v; bool changed = false;
	if (a.address_opt("eax", 0xffffffffULL, &v)) { CPU_EAX = (UINT32)v; changed = true; }
	if (a.address_opt("ebx", 0xffffffffULL, &v)) { CPU_EBX = (UINT32)v; changed = true; }
	if (a.address_opt("ecx", 0xffffffffULL, &v)) { CPU_ECX = (UINT32)v; changed = true; }
	if (a.address_opt("edx", 0xffffffffULL, &v)) { CPU_EDX = (UINT32)v; changed = true; }
	if (a.address_opt("esi", 0xffffffffULL, &v)) { CPU_ESI = (UINT32)v; changed = true; }
	if (a.address_opt("edi", 0xffffffffULL, &v)) { CPU_EDI = (UINT32)v; changed = true; }
	if (a.address_opt("ebp", 0xffffffffULL, &v)) { CPU_EBP = (UINT32)v; changed = true; }
	if (a.address_opt("esp", 0xffffffffULL, &v)) { CPU_ESP = (UINT32)v; changed = true; }
	if (a.address_opt("eip", 0xffffffffULL, &v)) { CPU_EIP = (UINT32)v; changed = true; }
	if (a.address_opt("eflags", 0xffffffffULL, &v)) { CPU_EFLAG = (UINT32)v | 2; changed = true; }
	if (!changed) throw arcl::bad_argument("give at least one of eax ebx ecx edx esi edi ebp esp eip eflags (segment registers are not writable)");
	put_registers(r.payload);
}
void read_memory(const Args& a, ToolResult& r, bool vram) {
	unsigned long long address = vram ? VRAM_B : 0;
	if (!a.address_opt("address", 0xffffffffULL, &address) && !vram) throw arcl::bad_argument("'address' is required");
	long long length = 64;
	if (!a.integer_opt("length", 1, 65536, &length)) a.integer_opt("count", 1, 65536, &length);
	if (address >= PHYS_LIMIT || address + (unsigned long long)length > PHYS_LIMIT) throw arcl::bad_argument("address/length must stay below physical 0x200000");
	std::vector<unsigned char> bytes((size_t)length);
	for (long long i = 0; i < length; ++i) bytes[(size_t)i] = memp_read8((UINT32)address + (UINT32)i);
	r.payload.set("address", jstr(hex(address, 8))); r.payload.set("length", jint(length)); r.payload.set("data", jstr(arcl::hex_bytes(&bytes[0], bytes.size())));
}
void tool_read_mem(const Args& a, ToolResult& r) { read_memory(a, r, false); }
void tool_vram(const Args& a, ToolResult& r) { read_memory(a, r, true); }
void tool_write_mem(const Args& a, ToolResult& r) {
	unsigned long long address = a.address_req("address", 0xffffffffULL);
	std::string data;
	if (!a.string_opt("data", &data) && !a.string_opt("data_hex", &data)) throw arcl::bad_argument("'data' (hex string) is required");
	std::vector<unsigned char> bytes;
	if (!arcl::parse_hex_bytes(data, bytes)) throw arcl::bad_argument("data must be an even number of hex digits without spaces");
	if (bytes.size() > 65536) throw ToolFailure("limit_exceeded", "at most 65536 bytes per write");
	if (address >= PHYS_LIMIT || address + bytes.size() > PHYS_LIMIT) throw arcl::bad_argument("address/length must stay below physical 0x200000");
	for (size_t i = 0; i < bytes.size(); ++i) memp_write8((UINT32)address + (UINT32)i, bytes[i]);
	for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = memp_read8((UINT32)address + (UINT32)i);
	r.payload.set("address", jstr(hex(address, 8))); r.payload.set("length", jint((long long)bytes.size())); r.payload.set("data", jstr(arcl::hex_bytes(&bytes[0], bytes.size())));
}
void tool_disasm(const Args& a, ToolResult& r) {
	unsigned long long start = CPU_EIP;
	a.address_opt("address", 0xffffffffULL, &start);
	long long count = a.integer("count", 8, 1, 128);
	UINT32 address = (UINT32)start;
	Json lines = Json::array(), ins = Json::array();
	for (long long i = 0; i < count; ++i) {
		disasm_context_t ctx; UINT32 next = address;
		if (disasm(&next, &ctx) != 0) break;
		lines.push(jstr(hex(address, 8) + ": " + ctx.str));
		Json o = Json::object(); o.set("address", jstr(hex(address, 8))); o.set("length", jint(next - address)); o.set("text", jstr(ctx.str));
		ins.push(o);
		address = next;
	}
	r.payload.set("segment", jstr("cs")); /* the address is an offset in the current CS, like EIP */
	r.payload.set("instructions", ins); r.payload.set("lines", lines);
}
void tool_stack(const Args& a, ToolResult& r) {
	long long count = a.integer("count", 16, 1, 1024);
	UINT32 address = SS_BASE + (CPU_ESP & 0xffff);
	if (address >= PHYS_LIMIT) throw arcl::bad_argument("the stack is outside physical 0x200000");
	UINT length = (UINT)min((long long)count * 2, (long long)(PHYS_LIMIT - address));
	std::vector<unsigned char> bytes(length);
	Json words = Json::array();
	for (UINT i = 0; i < length; ++i) bytes[i] = memp_read8(address + i);
	for (UINT i = 0; i + 1 < length; i += 2) words.push(jstr(hex(bytes[i] | (bytes[i + 1] << 8), 4)));
	r.payload.set("address", jstr(hex(address, 8))); r.payload.set("length", jint(length));
	r.payload.set("data", jstr(length ? arcl::hex_bytes(&bytes[0], length) : std::string())); r.payload.set("words", words);
}
void tool_breakpoint(const Args& a, ToolResult& r) {
	std::string action = a.string("action", "list");
	Json& p = r.payload;
	p.set("action", jstr(action));
	if (action == "add") {
		std::string type = a.string_req("type");
		if (type != "exec" && type != "read" && type != "write" && type != "access") throw arcl::bad_argument("type must be exec, read, write or access");
		unsigned long long address = a.address_req("address", 0xffffffffULL);
		long long length = a.integer("length", 1, 1, 65536);
		if (type != "exec" && address + (unsigned long long)length > PHYS_LIMIT) throw arcl::bad_argument("watchpoints must lie below physical 0x200000");
		Breakpoint bp = {next_breakpoint_id++, type, (UINT32)address, (UINT32)length};
		breakpoints.push_back(bp);
		skip_exec_check = false; /* a new breakpoint is checked from the next instruction on */
		p.set("id", jint(bp.id)); p.set("type", jstr(type)); p.set("address", jstr(hex(bp.address, 8))); p.set("length", jint(length));
	}
	else if (action == "remove") {
		long long id = -1;
		if (!a.integer_opt("id", 0, 0x7fffffff, &id) && !a.integer_opt("bp_id", 0, 0x7fffffff, &id)) throw arcl::bad_argument("'id' is required");
		bool found = false;
		for (std::vector<Breakpoint>::iterator it = breakpoints.begin(); it != breakpoints.end(); ++it) if (it->id == id) { breakpoints.erase(it); found = true; break; }
		if (!found) throw ToolFailure("not_found", "no breakpoint with that id");
		p.set("id", jint(id));
	}
	else if (action == "clear") { breakpoints.clear(); break_hit = BreakHit(); free_run_break = BreakHit(); }
	else if (action != "list") throw arcl::bad_argument("action must be add, remove, clear or list");
	Json list = Json::array();
	for (size_t i = 0; i < breakpoints.size(); ++i) list.push(breakpoint_json(breakpoints[i]));
	p.set("breakpoints", list);
}
/* ARCL v0.6 12.10: break reports carry the exact PC here.  Execution is
 * single-stepped whenever breakpoints are armed; the PC is the linear address
 * (CS base + EIP) taken by ia32_arcl_step at the start of the instruction.
 * Exec breaks stop before the instruction, watchpoints right after the
 * instruction that made the access.  (An interrupt accepted at that boundary
 * runs first; its handler's first instruction is then the one reported.)
 * These limits are documented in ARCL_MCP.md, as 12.10 asks. */
void tool_step(const Args& a, ToolResult& r) {
	long long count = a.integer("count", 1, 1, 100000);
	LONG before = frame_now();
	break_hit = BreakHit(); free_run_break = BreakHit(); skip_exec_check = true;
	long long used = 0; const char* reason = "step";
	for (; used < count; ++used) {
		BOOL complete = FALSE;
		if (!debug_step(false, &complete)) {
			if (used == 0) throw ToolFailure("unsupported", "instruction stepping is unavailable with the current CPU backend");
			reason = "stopped"; break;
		}
		if (break_hit.hit) { if (break_hit.type != "exec") ++used; reason = "breakpoint"; break; }
	}
	Json& p = r.payload;
	p.set("instructions_used", jint(used)); p.set("frames_used", jint(frame_now() - before)); p.set("stop_reason", jstr(reason));
	if (break_hit.hit) p.set("break", break_json(break_hit));
	Json regs = Json::object(); put_registers(regs); p.set("registers", regs);
	p.set("pc", *regs.get("pc"));
}

void tool_video(const Args&, ToolResult& r) {
	Json& p = r.payload;
	p.set("display", jint(gdc.display)); p.set("mode1", jint(gdc.mode1)); p.set("mode2", jint(gdc.mode2)); p.set("analog_mode", jint(gdc.analog));
	p.set("text_enabled", jbool((gdcs.textdisp & GDCSCRN_ENABLE) != 0)); p.set("graphics_enabled", jbool((gdcs.grphdisp & GDCSCRN_ENABLE) != 0));
	p.set("vsync", jint(gdc.vsync));
	Json screen = Json::object(); screen.set("width", jint(dsync.scrnxmax)); screen.set("height", jint(dsync.scrnymax)); p.set("screen", screen);
}
void tool_palette(const Args&, ToolResult& r) {
	Json entries = Json::array();
	for (int i = 0; i < 16; ++i) { char b[16]; sprintf_s(b, "#%06x", (unsigned)(np2_pal32[NP2PAL_GRPH + i].d & 0xffffff)); entries.push(jstr(b)); }
	r.payload.set("entries", entries);
}
void tool_sprites(const Args&, ToolResult& r) {
	Json& p = r.payload;
	p.set("supported", jbool(false));
	p.set("reason", jstr("PC-98 graphics are GDC/EGC planar VRAM and have no hardware sprite or background-object engine"));
	Json alt = Json::array(); alt.push(jstr("arcl_video")); alt.push(jstr("arcl_vram")); alt.push(jstr("pc98_gdc")); alt.push(jstr("pc98_egc"));
	p.set("alternative_tools", alt);
	Json planes = Json::array();
	const char* names[] = {"blue", "red", "green"}; const UINT32 bases[] = {0xa8000, 0xb0000, 0xb8000};
	for (int i = 0; i < 3; ++i) { Json o = Json::object(); o.set("plane", jstr(names[i])); o.set("address", jstr(hex(bases[i], 8))); planes.push(o); }
	p.set("planar_vram", planes);
}
void tool_dma(const Args&, ToolResult& r) {
	Json ch = Json::array();
	for (int i = 0; i < 8; ++i) {
		Json o = Json::object();
		o.set("channel", jint(i)); o.set("address", jstr(hex(dmac.dmach[i].adrs.d, 8))); o.set("count", jint(dmac.dmach[i].leng.w));
		o.set("mode", jint(dmac.dmach[i].mode)); o.set("masked", jbool(dmac.dmach[i].mask != 0));
		ch.push(o);
	}
	r.payload.set("channels", ch);
}
void tool_irq(const Args&, ToolResult& r) {
	for (int i = 0; i < 2; ++i) {
		Json o = Json::object(); o.set("irr", jint(pic.pi[i].irr)); o.set("isr", jint(pic.pi[i].isr)); o.set("imr", jint(pic.pi[i].imr));
		r.payload.set(i ? "slave" : "master", o);
	}
}
void tool_gdc(const Args&, ToolResult& r) {
	Json& p = r.payload;
	p.set("display", jint(gdc.display)); p.set("mode1", jint(gdc.mode1)); p.set("mode2", jint(gdc.mode2)); p.set("analog", jint(gdc.analog));
	p.set("palnum", jint(gdc.palnum)); p.set("dispclock", jint(gdc.dispclock)); p.set("vsyncclock", jint(gdc.vsyncclock));
	p.set("vclock_x10", jint(gdc.vclock)); p.set("textdisp", jint(gdcs.textdisp)); p.set("grphdisp", jint(gdcs.grphdisp));
}
void tool_egc(const Args&, ToolResult& r) {
	Json& p = r.payload;
	p.set("access", jint(egc.access)); p.set("fgbg", jint(egc.fgbg)); p.set("ope", jint(egc.ope)); p.set("fg", jint(egc.fg));
	p.set("bg", jint(egc.bg)); p.set("shift", jint(egc.sft)); p.set("length", jint(egc.leng)); p.set("remain", jint(egc.remain));
}

void tool_snapshot(const Args& a, ToolResult& r) {
	std::string action = a.string_req("action");
	Json& p = r.payload;
	p.set("action", jstr(action));
	if (action == "list") {
		Json list = Json::array();
		std::basic_string<OEMCHAR> pattern = oem_path(folder("arcl-snapshots") + "\\*.state");
		WIN32_FIND_DATA data; HANDLE find = FindFirstFile(pattern.c_str(), &data);
		if (find != INVALID_HANDLE_VALUE) {
			do { std::string n = utf8_text(data.cFileName); if (n.size() > 6) list.push(jstr(n.substr(0, n.size() - 6))); } while (FindNextFile(find, &data));
			FindClose(find);
		}
		p.set("snapshots", list);
		return;
	}
	std::string slot;
	if (!a.string_opt("name", &slot) && !a.string_opt("slot", &slot) && !a.string_opt("snapshot_name", &slot)) throw arcl::bad_argument("'name' is required");
	if (!arcl::valid_slot_name(slot)) throw arcl::bad_argument("name must be 1..64 characters of A-Z a-z 0-9 _ -");
	std::string path = slot_path("arcl-snapshots", slot);
	p.set("name", jstr(slot)); p.set("slot", jstr(slot)); p.set("path", jstr(path));
	if (action == "save" || action == "create") save_state_file(path);
	else if (action == "load" || action == "restore") { int rc = load_state_file(path); if (rc) p.set("load_flags", jint(rc)); }
	else if (action == "delete") {
		if (!file_exists(path)) throw ToolFailure("not_found", "no snapshot named " + slot);
		DeleteFile(oem_path(path).c_str()); DeleteFile(oem_path(path + ".arcl").c_str()); DeleteFile(oem_path(path + ".arcl.pic").c_str());
	}
	else throw arcl::bad_argument("action must be save, load, list or delete (create/restore are aliases)");
}
void tool_rewind(const Args& a, ToolResult& r) {
	std::string action = a.string("action", "rewind");
	Json& p = r.payload;
	p.set("action", jstr(action));
	if (action == "clear") clear_rewind_history();
	else if (action == "configure") {
		long long capacity = a.integer_req("capacity", 0, 600);
		rewind_capacity = (size_t)capacity;
		while (rewind_history.size() > rewind_capacity) { discard_rewind_entry(rewind_history.front()); rewind_history.pop_front(); }
	}
	else if (action == "rewind") {
		long long frames = a.integer_req("frames", 1, 36000);
		UINT restored = 0;
		if (!rewind_frames((UINT)frames, &restored)) throw ToolFailure("not_found", "the requested frame is not in the MCP frame-history ring");
		p.set("frames_rewound", jint(restored));
	}
	else if (action != "status") throw arcl::bad_argument("action must be rewind, configure, clear or status");
	put_rewind_status(p);
}
void tool_speed(const Args& a, ToolResult& r) {
	long long percent = 0;
	if (a.integer_opt("percent", 1, 8000, &percent)) { np2cfg.emuspeed = (UINT32)percent; timing_setspeed(np2cfg.emuspeed * 128 / 100); }
	r.payload.set("percent", jint(np2cfg.emuspeed));
}

void tool_input_macro(const Args& a, ToolResult& r);

struct ToolDef { int layer; ToolFn fn; const char* json; };
/* The tools/list entries.  Descriptions start "Common (arcl)" or
 * "Machine-specific (pc98)" (spec 7.5).  The static extractor reads this
 * table, so keep one entry per line: layer, function, raw-string JSON. */
const ToolDef TOOL_DEFS[] = {
{LAYER_CONTROL, tool_status, R"J({"name":"arcl_status","description":"Common (arcl) Control. PC-98 state for the Observe-Think-Act loop: arcl_spec, server, layers, fps (real PC-98 vertical rate), screen size, features, and a pending free-running break.","inputSchema":{"type":"object","properties":{}}})J"},
{LAYER_CONTROL, tool_run, R"J({"name":"arcl_run","description":"Common (arcl) Control. Run exactly `frames` frames, or stop early when text_match appears on the text screen after the call (needs l1) or, only when until_break is true, at a breakpoint (needs l2; runs instruction by instruction). Returns frames_used and stop_reason frames/text_match/breakpoint/stopped.","inputSchema":{"type":"object","properties":{"frames":{"type":"integer","minimum":1,"maximum":36000},"text_match":{"type":"string"},"until_break":{"type":"boolean"}},"required":["frames"]}})J"},
{LAYER_CONTROL, tool_pause, R"J({"name":"arcl_pause","description":"Common (arcl) Control. Pause the emulator.","inputSchema":{"type":"object","properties":{}}})J"},
{LAYER_CONTROL, tool_resume, R"J({"name":"arcl_resume","description":"Common (arcl) Control. Resume continuous execution. With breakpoints set, frames run instruction by instruction and a hit pauses the machine (reported by arcl_status/arcl_pause as break).","inputSchema":{"type":"object","properties":{}}})J"},
{LAYER_CONTROL, tool_reset, R"J({"name":"arcl_reset","description":"Common (arcl) Control. Reset the PC-98 and release ARCL-held input. The frame counter keeps counting.","inputSchema":{"type":"object","properties":{}}})J"},
{LAYER_CONTROL, tool_save_state, R"J({"name":"arcl_save_state","description":"Common (arcl) Control. Save the whole machine to a named persistent slot (arcl-states/<slot>.state) or to a path below the working directory; the same name overwrites. Give slot or path.","inputSchema":{"type":"object","properties":{"slot":{"type":"string","pattern":"^[A-Za-z0-9_-]{1,64}$"},"path":{"type":"string"}}}})J"},
{LAYER_CONTROL, tool_load_state, R"J({"name":"arcl_load_state","description":"Common (arcl) Control. Load a state saved by arcl_save_state (slot or path); restores the frame counter too.","inputSchema":{"type":"object","properties":{"slot":{"type":"string","pattern":"^[A-Za-z0-9_-]{1,64}$"},"path":{"type":"string"}}}})J"},
{LAYER_L0, tool_screenshot, R"J({"name":"arcl_screenshot","description":"Common (arcl) Observation, L0. Capture the PC-98 frame as a PNG image block; optional crop (x, y, w, h), nearest-neighbour scale 1-16, grid lines every `grid` source pixels (true = 8; needs scale 2 or more), and path to also save the PNG below the working directory.","inputSchema":{"type":"object","properties":{"x":{"type":"integer","minimum":0},"y":{"type":"integer","minimum":0},"w":{"type":"integer","minimum":1},"h":{"type":"integer","minimum":1},"scale":{"type":"integer","minimum":1,"maximum":16},"grid":{"type":["integer","boolean"],"minimum":0},"path":{"type":"string"},"inline":{"type":"boolean"}}}})J"},
{LAYER_L0, tool_audio_record, R"J({"name":"arcl_audio_record","description":"Common (arcl) Observation, L0. Advance `frames` frames while recording the mixer output to a WAV in arcl-audio/; returns frames_used, peak, rms, silent, first_sound_sample, rate, samples, path.","inputSchema":{"type":"object","properties":{"frames":{"type":"integer","minimum":1,"maximum":36000},"path":{"type":"string"},"silence_threshold":{"type":"integer","minimum":0,"maximum":32767}},"required":["frames"]}})J"},
{LAYER_L0, tool_input_state, R"J({"name":"arcl_input_state","description":"Common (arcl) Observation, L0. Keys held by ARCL (canonical names), joypad buttons held per port, mouse buttons and pending movement.","inputSchema":{"type":"object","properties":{}}})J"},
{LAYER_L0, tool_key, R"J({"name":"arcl_key","description":"Common (arcl) Action, L0. Press, release or tap a PC-98 key by name (case-insensitive): a-z 0-9 return space escape backspace tab shift ctrl up down left right home insert delete f1-f10 minus caret backslash at leftbracket rightbracket semicolon colon comma period slash underscore, PC-98 extras stop copy nfer xfer kana grph caps help rollup rolldown vf1-vf5 (alias f11-f15) kp0-kp9 and more. tap holds exactly `frames` frames.","inputSchema":{"type":"object","properties":{"key":{"type":["string","integer"]},"action":{"type":"string","enum":["press","release","tap"]},"frames":{"type":"integer","minimum":1,"maximum":36000}},"required":["key","action"]}})J"},
{LAYER_L0, tool_type, R"J({"name":"arcl_type","description":"Common (arcl) Action, L0. Type UTF-8 text; each ASCII character is held `frames` frames (default 1). Non-ASCII text uses the Kanji-paste setting, otherwise it is dropped; so is what the program has not taken after 600 frames without reading a key. Returns typed, dropped, frames_used.","inputSchema":{"type":"object","properties":{"text":{"type":"string"},"frames":{"type":"integer","minimum":1,"maximum":3600}},"required":["text"]}})J"},
{LAYER_L0, tool_mouse, R"J({"name":"arcl_mouse","description":"Common (arcl) Action, L0. PC-98 bus mouse: move by dx/dy (applied from the next frame; no time passes), or press/release/tap the left or right button (tap advances `frames`).","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["move","press","release","tap"]},"dx":{"type":"integer"},"dy":{"type":"integer"},"button":{"type":"string","enum":["left","right"]},"frames":{"type":"integer","minimum":1,"maximum":36000}},"required":["action"]}})J"},
{LAYER_L0, tool_joypad, R"J({"name":"arcl_joypad","description":"Common (arcl) Action, L0. Press, release or tap a button of the PC-98 ARCL joystick (port 0): up down left right a (trigger 1) b (trigger 2).","inputSchema":{"type":"object","properties":{"port":{"type":"integer","minimum":0,"maximum":0},"button":{"type":"string","enum":["up","down","left","right","a","b"]},"action":{"type":"string","enum":["press","release","tap"]},"frames":{"type":"integer","minimum":1,"maximum":36000}},"required":["button","action"]}})J"},
{LAYER_L0, tool_clear_input, R"J({"name":"arcl_clear_input","description":"Common (arcl) Action, L0. Release every key, joypad button and mouse button held by ARCL.","inputSchema":{"type":"object","properties":{}}})J"},
{LAYER_L0, tool_input_macro, R"J({"name":"arcl_input_macro","description":"Common (arcl) Action, L0. Run up to 256 steps in order at frame boundaries. Each step is {\"tool\": \"arcl_key\", \"args\": {...}} with the single tool's arguments; tools: arcl_key arcl_type arcl_mouse arcl_joypad arcl_clear_input arcl_run arcl_screenshot arcl_console_read arcl_input_state. Returns steps_completed, frames_used, results; on failure also failed_step and error.","inputSchema":{"type":"object","properties":{"steps":{"type":"array","items":{"type":"object","properties":{"tool":{"type":"string"},"args":{"type":"object"}},"required":["tool"]}}},"required":["steps"]}})J"},
{LAYER_L1, tool_console_read, R"J({"name":"arcl_console_read","description":"Common (arcl) Observation, L1. Decode the 80x25 PC-98 text VRAM (ANK, half-width kana and JIS kanji) into UTF-8 lines.","inputSchema":{"type":"object","properties":{}}})J"},
{LAYER_L1, tool_host_dir, R"J({"name":"arcl_host_dir","description":"Common (arcl) Observation, L1. List the root of Neko Project's configured host drive (nothing else on the host).","inputSchema":{"type":"object","properties":{}}})J"},
{LAYER_L1, tool_command, R"J({"name":"arcl_command","description":"Common (arcl) Action, L1. Type a command and RETURN, run `frames` frames (default 120), and return the console lines.","inputSchema":{"type":"object","properties":{"command":{"type":"string"},"frames":{"type":"integer","minimum":1,"maximum":36000}},"required":["command"]}})J"},
{LAYER_L1, tool_mount, R"J({"name":"arcl_mount","description":"Common (arcl) Action, L1. Insert or eject floppy (drive 0-3) or SASI/IDE HDD images, or list what is mounted.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["insert","eject","list"]},"kind":{"type":"string","enum":["floppy","hdd"]},"drive":{"type":"integer","minimum":0,"maximum":3},"path":{"type":"string"},"read_only":{"type":"boolean"}},"required":["action"]}})J"},
{LAYER_L2, tool_registers, R"J({"name":"arcl_registers","description":"Common (arcl) Observation, L2. IA-32 registers as \"0x...\" strings, plus pc (linear CS base + EIP).","inputSchema":{"type":"object","properties":{}}})J"},
{LAYER_L2, tool_write_registers, R"J({"name":"arcl_write_registers","description":"Common (arcl) Action, L2. Set general registers, eip or eflags (integer or \"0x...\" string). Segment registers are not writable.","inputSchema":{"type":"object","properties":{"eax":{"type":["integer","string"]},"ebx":{"type":["integer","string"]},"ecx":{"type":["integer","string"]},"edx":{"type":["integer","string"]},"esi":{"type":["integer","string"]},"edi":{"type":["integer","string"]},"ebp":{"type":["integer","string"]},"esp":{"type":["integer","string"]},"eip":{"type":["integer","string"]},"eflags":{"type":["integer","string"]}}}})J"},
{LAYER_L2, tool_read_mem, R"J({"name":"arcl_read_mem","description":"Common (arcl) Observation, L2. Read physical memory below 0x200000; address is an integer or a \"0x...\" string; data comes back as lower-case hex.","inputSchema":{"type":"object","properties":{"address":{"type":["integer","string"]},"length":{"type":"integer","minimum":1,"maximum":65536}},"required":["address","length"]}})J"},
{LAYER_L2, tool_write_mem, R"J({"name":"arcl_write_mem","description":"Common (arcl) Action, L2. Write hex bytes (data) to physical memory below 0x200000 and return the bytes read back.","inputSchema":{"type":"object","properties":{"address":{"type":["integer","string"]},"data":{"type":"string"}},"required":["address","data"]}})J"},
{LAYER_L2, tool_disasm, R"J({"name":"arcl_disasm","description":"Common (arcl) Observation, L2. Disassemble IA-32 code; address is an offset in the current CS, like EIP (default EIP).","inputSchema":{"type":"object","properties":{"address":{"type":["integer","string"]},"count":{"type":"integer","minimum":1,"maximum":128}}}})J"},
{LAYER_L2, tool_stack, R"J({"name":"arcl_stack","description":"Common (arcl) Observation, L2. Read `count` 16-bit words at SS:SP.","inputSchema":{"type":"object","properties":{"count":{"type":"integer","minimum":1,"maximum":1024}}}})J"},
{LAYER_L2, tool_breakpoint, R"J({"name":"arcl_breakpoint","description":"Common (arcl) Action, L2. Add, remove, clear or list breakpoints: exec (linear address CS base + EIP) or read/write/access watchpoints on physical memory. add returns id; remove takes id.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["add","remove","clear","list"]},"id":{"type":"integer"},"type":{"type":"string","enum":["exec","read","write","access"]},"address":{"type":["integer","string"]},"length":{"type":"integer","minimum":1,"maximum":65536}}}})J"},
{LAYER_L2, tool_step, R"J({"name":"arcl_step","description":"Common (arcl) Action, L2. Execute `count` IA-32 instructions (default 1), stopping early at a breakpoint; returns the registers and the exact pc.","inputSchema":{"type":"object","properties":{"count":{"type":"integer","minimum":1,"maximum":100000}}}})J"},
{LAYER_L3, tool_video, R"J({"name":"arcl_video","description":"Common (arcl) Observation, L3. Decoded PC-98 display-controller state.","inputSchema":{"type":"object","properties":{}}})J"},
{LAYER_L3, tool_sprites, R"J({"name":"arcl_sprites","description":"Common (arcl) Observation, L3. Reports that the PC-98 has no sprite/BG engine and where the planar VRAM is.","inputSchema":{"type":"object","properties":{}}})J"},
{LAYER_L3, tool_palette, R"J({"name":"arcl_palette","description":"Common (arcl) Observation, L3. The 16 active graphic palette entries as #rrggbb.","inputSchema":{"type":"object","properties":{}}})J"},
{LAYER_L3, tool_dma, R"J({"name":"arcl_dma","description":"Common (arcl) Observation, L3. DMA channels.","inputSchema":{"type":"object","properties":{}}})J"},
{LAYER_L3, tool_irq, R"J({"name":"arcl_irq","description":"Common (arcl) Observation, L3. PIC interrupt state.","inputSchema":{"type":"object","properties":{}}})J"},
{LAYER_L3, tool_vram, R"J({"name":"arcl_vram","description":"Common (arcl) Observation, L3. Read PC-98 VRAM by physical address (default 0xa8000, the blue plane).","inputSchema":{"type":"object","properties":{"address":{"type":["integer","string"]},"length":{"type":"integer","minimum":1,"maximum":65536}}}})J"},
{LAYER_L3, tool_gdc, R"J({"name":"pc98_gdc","description":"Machine-specific (pc98) Observation, L3. Detailed uPD7220 GDC state.","inputSchema":{"type":"object","properties":{}}})J"},
{LAYER_L3, tool_egc, R"J({"name":"pc98_egc","description":"Machine-specific (pc98) Observation, L3. Detailed EGC state.","inputSchema":{"type":"object","properties":{}}})J"},
{LAYER_L4, tool_snapshot, R"J({"name":"arcl_snapshot","description":"Common (arcl) Control, L4. Save, load, list or delete experiment snapshots by `name` (arcl-snapshots/). create and restore are aliases of save and load, and slot of name.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["save","load","list","delete","create","restore"]},"name":{"type":"string"},"slot":{"type":"string"}},"required":["action"]}})J"},
{LAYER_L4, tool_rewind, R"J({"name":"arcl_rewind","description":"Common (arcl) Control, L4. Rewind the MCP-driven frame-history ring; configure its capacity (default 0: no per-frame capture; a capacity of 1-600 turns capture on and saves a state to disk every frame, which makes arcl_run much slower), clear it, or read its status.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["rewind","configure","clear","status"]},"frames":{"type":"integer","minimum":1},"capacity":{"type":"integer","minimum":0,"maximum":600}}}})J"},
{LAYER_L4, tool_speed, R"J({"name":"arcl_speed","description":"Common (arcl) Control, L4. Get or set the continuous-run speed in percent of real time; fixed-frame tools are not affected.","inputSchema":{"type":"object","properties":{"percent":{"type":"integer","minimum":1,"maximum":8000}}}})J"},
};
const size_t TOOL_COUNT = sizeof(TOOL_DEFS) / sizeof(TOOL_DEFS[0]);
std::vector<Json> tool_json;   /* parsed TOOL_DEFS[i].json */
std::vector<std::string> tool_names;
void load_tool_table() {
	if (!tool_json.empty()) return;
	for (size_t i = 0; i < TOOL_COUNT; ++i) {
		Json j; arcl::json_parse(TOOL_DEFS[i].json, &j, NULL);
		tool_json.push_back(j);
		const Json* n = j.get("name"); tool_names.push_back(n ? n->s : std::string());
	}
}
int tool_index(const std::string& name) {
	load_tool_table();
	for (size_t i = 0; i < TOOL_COUNT; ++i) if (tool_names[i] == name) return (int)i;
	return -1;
}

/* 12.7 macro.  Steps: {"tool": "...", "args": {...}} (canonical).  The old
 * {"action": press|release|tap|run|type|mouse|joypad|clear, ...} steps and the
 * {"op": key|type|..., ...} shorthand are still accepted. */
bool macro_tool_allowed(const std::string& t) {
	static const char* allowed[] = {"arcl_key", "arcl_type", "arcl_mouse", "arcl_joypad", "arcl_clear_input", "arcl_run", "arcl_screenshot", "arcl_console_read", "arcl_input_state"};
	for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); ++i) if (t == allowed[i]) return true;
	return false;
}
bool normalize_step(const Json& step, std::string* tool, Json* args, std::string* why) {
	if (!step.is_object()) { *why = "a step must be an object"; return false; }
	*args = Json::object();
	if (const Json* t = step.get("tool")) {
		if (t->type != Json::STR) { *why = "step tool must be a string"; return false; }
		*tool = t->s;
		if (const Json* g = step.get("args")) {
			if (g->is_null()) {}
			else if (!g->is_object()) { *why = "step args must be an object"; return false; }
			else *args = *g;
		}
		return true;
	}
	const Json* op = step.get("op");
	const Json* action = step.get("action");
	std::string kind = op && op->type == Json::STR ? op->s : (action && action->type == Json::STR ? action->s : std::string());
	if (kind.empty()) { *why = "a step needs \"tool\" (and \"args\")"; return false; }
	for (size_t i = 0; i < step.obj.size(); ++i) if (step.obj[i].first != "op" && (op || step.obj[i].first != "action")) args->set(step.obj[i].first, step.obj[i].second);
	if (op) { *tool = (kind == "clear") ? std::string("arcl_clear_input") : "arcl_" + kind; return true; }
	if (kind == "press" || kind == "release" || kind == "tap") { *tool = "arcl_key"; args->set("action", jstr(kind)); }
	else if (kind == "run") *tool = "arcl_run";
	else if (kind == "type") *tool = "arcl_type";
	else if (kind == "mouse") *tool = "arcl_mouse";
	else if (kind == "joypad") *tool = "arcl_joypad";
	else if (kind == "clear") *tool = "arcl_clear_input";
	else { *why = "unknown step action: " + kind; return false; }
	return true;
}
void tool_input_macro(const Args& a, ToolResult& r) {
	const Json* steps = a.raw("steps");
	if (!steps || steps->is_null()) throw arcl::bad_argument("'steps' is required");
	if (steps->type != Json::ARR) throw arcl::wrong_type("steps", "an array");
	if (steps->arr.empty() || steps->arr.size() > 256) throw arcl::bad_argument("steps must hold 1..256 steps");
	std::vector<std::string> tools(steps->arr.size()); std::vector<Json> args(steps->arr.size());
	Json fail = Json::object();
	fail.set("steps_completed", jint(0)); fail.set("frames_used", jint(0)); fail.set("results", Json::array());
	for (size_t i = 0; i < steps->arr.size(); ++i) { /* validate every step before running any */
		std::string why;
		bool ok = normalize_step(steps->arr[i], &tools[i], &args[i], &why);
		if (ok && !macro_tool_allowed(tools[i])) { ok = false; why = "tool not allowed in a macro: " + tools[i]; }
		if (ok && !layer_on(TOOL_DEFS[tool_index(tools[i])].layer)) { ok = false; why = "the layer of " + tools[i] + " is not enabled by --mcp-layers"; }
		if (!ok) { fail.set("failed_step", jint((long long)i)); throw ToolFailure("bad_argument", "step " + std::to_string((unsigned long long)i) + ": " + why, fail); }
	}
	Json results = Json::array(); long long frames = 0; size_t done = 0;
	for (; done < tools.size(); ++done) {
		ToolResult step;
		std::string code, message;
		try {
			Args sa(&args[done]);
			TOOL_DEFS[tool_index(tools[done])].fn(sa, step);
		}
		catch (const ToolFailure& f) { code = f.code; message = f.message; }
		catch (const RpcError& e) { code = "bad_argument"; message = e.message; }
		if (!code.empty()) {
			fail.set("steps_completed", jint((long long)done)); fail.set("frames_used", jint(frames)); fail.set("results", results);
			fail.set("failed_step", jint((long long)done));
			throw ToolFailure(code, "step " + std::to_string((unsigned long long)done) + " (" + tools[done] + "): " + message, fail);
		}
		add_status(step.payload);
		const Json* used = step.payload.get("frames_used"); if (used && used->is_int) frames += used->i;
		for (size_t k = 0; k < step.images.size(); ++k) { step.payload.set("image_index", jint((long long)r.images.size())); r.images.push_back(step.images[k]); }
		Json item = Json::object(); item.set("tool", jstr(tools[done])); item.set("result", step.payload);
		results.push(item);
	}
	r.payload.set("steps_completed", jint((long long)done)); r.payload.set("frames_used", jint(frames)); r.payload.set("results", results);
}

class Pc98Backend : public arcl::Backend {
public:
	Json tools_list() {
		load_tool_table();
		Json out = Json::array();
		for (size_t i = 0; i < TOOL_COUNT; ++i) if (layer_on(TOOL_DEFS[i].layer)) out.push(tool_json[i]);
		return out;
	}
	bool tool_exposed(const std::string& name) { int i = tool_index(name); return i >= 0 && layer_on(TOOL_DEFS[i].layer); }
	void add_common_fields(Json& payload) { add_status(payload); }
	ToolResult call_tool(const std::string& name, const Args& args) { ToolResult r; TOOL_DEFS[tool_index(name)].fn(args, r); return r; }
	std::string instructions() {
		return "ARCL MCP server for the NEC PC-98 (machine \"pc98\", Neko Project 21/W), ARCL spec 0.6. Observe-Think-Act: "
			"observe with arcl_screenshot / arcl_console_read / arcl_status, act with arcl_key (key names) / arcl_type / arcl_mouse / arcl_joypad, "
			"then advance time with arcl_run {frames}. The machine starts paused; every reply carries machine, frame, state and running.";
	}
	std::string server_name() { return SERVER_NAME; }
	std::string server_version() { return SERVER_VERSION; }
};
Pc98Backend backend;

/* ---------------------------------------------------------------- stdio */

/* The client closed its end of stdin.  Set only for a real end of file, not for
 * a stdin that was never there (--mcp started by hand, without a pipe). */
bool stdin_closed = false;

/* Reads one line.  A line over the limit is skipped to its end and reported
 * through *too_long (the caller answers -32700 and carries on). */
bool read_stdio_line(std::string& line, bool* too_long) {
	HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
	if (input == NULL || input == INVALID_HANDLE_VALUE) return false;
	line.clear(); *too_long = false;
	for (;;) {
		char c;
		DWORD count = 0;
		const BOOL ok = ReadFile(input, &c, 1, &count, NULL);
		if (!ok || count == 0) {
			stdin_closed = ok || GetLastError() == ERROR_BROKEN_PIPE || GetLastError() == ERROR_HANDLE_EOF;
			return !line.empty() || *too_long;
		}
		if (c == '\n') return true;
		if (*too_long) continue;
		if (c != '\r') line += c;
		if (line.size() > 16 * 1024 * 1024) { *too_long = true; line.clear(); }
	}
}
void write_stdio_line(const std::string& line) {
	HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
	if (output == NULL || output == INVALID_HANDLE_VALUE) return;
	std::string message = line + "\n";
	DWORD written = 0;
	WriteFile(output, message.data(), (DWORD)message.size(), &written, NULL);
}
unsigned __stdcall server_main(void*) {
	std::string line; bool too_long = false;
	while (server_running && read_stdio_line(line, &too_long)) {
		if (too_long) { write_stdio_line(arcl::rpc_error_line("null", -32700, "Parse error: line longer than 16 MiB")); continue; }
		if (line.find_first_not_of(" \t\r") == std::string::npos) continue;
		Request* request = new Request(line);
		EnterCriticalSection(&queue_lock); requests.push_back(request); LeaveCriticalSection(&queue_lock);
		WaitForSingleObject(request->done, INFINITE);
		if (!request->reply.empty()) write_stdio_line(request->reply);
		delete request;
	}
	/* The client is gone and nothing else can drive this instance: leave
	 * through the normal exit path, without the "really quit?" dialog. */
	if (server_running && stdin_closed) PostMessage(g_hWndMain, WM_NP2CMD, 0, NP2CMD_EXIT);
	return 0;
}
} /* namespace */

extern "C" void arcl_mcp_memory_access(UINT32 address, UINT length, BOOL write) {
	if (!watch_execution || break_hit.hit) return;
	for (size_t i = 0; i < breakpoints.size(); ++i) {
		const Breakpoint& bp = breakpoints[i];
		bool matches = (bp.type == "access") || (write && bp.type == "write") || (!write && bp.type == "read");
		if (matches && ranges_overlap(address, length, bp.address, bp.length)) { record_breakpoint(bp, current_pc, address, length, write != FALSE); return; }
	}
}
extern "C" void arcl_mcp_instruction_begin(UINT32 linear_pc) { current_pc = linear_pc; }
extern "C" void arcl_mcp_audio_samples(const SINT32 *pcm, UINT frames) {
	if (!audio_stats.active || !pcm) return;
	for (UINT i = 0; i < frames * 2; ++i) {
		SINT64 sample = pcm[i]; if (sample > 32767) sample = 32767; else if (sample < -32768) sample = -32768;
		UINT magnitude = (UINT)(sample < 0 ? -sample : sample); if (magnitude > audio_stats.peak) audio_stats.peak = magnitude;
		audio_stats.sum_squares += (UINT64)(sample * sample);
		if (audio_stats.first_non_silent < 0 && magnitude > audio_stats.threshold) audio_stats.first_non_silent = (SINT64)(audio_stats.frames + i / 2);
	}
	audio_stats.frames += frames;
}
extern "C" UINT8 arcl_mcp_mouse_overlay(SINT16 *x, SINT16 *y, int clear) {
	if (!server_running) return 0xff;
	long nx = (long)*x + mouse_dx, ny = (long)*y + mouse_dy;
	if (nx > 32767) nx = 32767; else if (nx < -32768) nx = -32768;
	if (ny > 32767) ny = 32767; else if (ny < -32768) ny = -32768;
	*x = (SINT16)nx; *y = (SINT16)ny;
	if (clear) mouse_dx = mouse_dy = 0;
	UINT8 mask = 0xff;
	if (mouse_left) mask &= (UINT8)~0x80;   /* uPD8255A_LEFTBIT, active low */
	if (mouse_right) mask &= (UINT8)~0x20;  /* uPD8255A_RIGHTBIT */
	return mask;
}
/* ARCL v0.6 12.3: a breakpoint hit while free running (arcl_resume) stops the
 * machine like a debugger.  While breakpoints are
 * armed, free-running frames are executed instruction by instruction here; a
 * hit pauses the emulator, and arcl_status / arcl_pause report it as
 * stop_reason "breakpoint" with break{...}. */
bool arcl_mcp_free_run_frame() {
	if (!server_running || !arcl_mcp_is_running()) return false;
	if (breakpoints.empty() && !arcl_mcp_debug_frame_open()) return false;
	BOOL complete = FALSE;
	while (!complete) {
		if (!debug_step(true, &complete)) { arcl_mcp_set_paused(TRUE); return true; }
		if (break_hit.hit) { free_run_break = break_hit; break_hit = BreakHit(); arcl_mcp_set_paused(TRUE); return true; }
	}
	return true;
}
int arcl_mcp_parse_layers(const char *text) { return arcl::parse_layers(text); }
void arcl_mcp_capture_rewind() { if (!arcl_mcp_debug_frame_open()) capture_rewind_frame(); }
void arcl_mcp_start(int mask) {
	if (server_running) return;
	if (mask < 0) {
		HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
		const char message[] = "np21w: --mcp-layers must be a comma list of control,l0,l1,l2,l3,l4 or all (or a single number 0-4)\n";
		DWORD written = 0;
		if (err != NULL && err != INVALID_HANDLE_VALUE) WriteFile(err, message, (DWORD)(sizeof(message) - 1), &written, NULL);
		ExitProcess(2);
	}
	layer_mask = mask & arcl::LAYER_BITS_ALL;
	load_tool_table();
	InitializeCriticalSection(&queue_lock); queue_ready = true; server_running = true;
	unsigned id; server_thread = (HANDLE)_beginthreadex(NULL, 0, server_main, NULL, 0, &id);
}
void arcl_mcp_stop() { if (!server_running) return; server_running = false; if (server_thread) { WaitForSingleObject(server_thread, 200); CloseHandle(server_thread); server_thread = NULL; } clear_rewind_history(); if (queue_ready) { DeleteCriticalSection(&queue_lock); queue_ready = false; } }
void arcl_mcp_poll() { if (!queue_ready) return; Request* request = NULL; EnterCriticalSection(&queue_lock); if (!requests.empty()) { request = requests.front(); requests.pop_front(); } LeaveCriticalSection(&queue_lock); if (request) { request->reply = arcl::handle_line(request->json, backend); SetEvent(request->done); } }
void arcl_mcp_frame_advanced() { InterlockedIncrement(&frame_number); }
