/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2026, manymids */
/* ARCL MCP server for Neko Project 21/W.  The stdio thread never accesses
 * emulator state directly; requests are executed by arcl_mcp_poll() on the
 * dedicated emulation thread. */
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
#include <sstream>
#include <process.h>
#include <math.h>

namespace {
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
int enabled_layer = 4;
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
	UINT32 address;
	UINT length;
	bool write;
	BreakHit() : hit(false), id(0), address(0), length(0), write(false) {}
};
std::vector<Breakpoint> breakpoints;
int next_breakpoint_id = 1;
bool watch_execution = false;
BreakHit break_hit;
struct AudioStats {
	bool active;
	UINT threshold;
	UINT64 frames;
	UINT64 sum_squares;
	UINT peak;
	SINT64 first_non_silent;
	AudioStats() : active(false), threshold(0), frames(0), sum_squares(0), peak(0), first_non_silent(-1) {}
};
AudioStats audio_stats;
struct RewindEntry {
	LONG frame;
	std::string path;
	bool keys[128];
	SINT16 mouse_x, mouse_y;
	UINT8 mouse_buttons, joypad;
};
std::deque<RewindEntry> rewind_history;
size_t rewind_capacity = 120;
bool rewind_loading = false;
static std::basic_string<OEMCHAR> oem_path(const std::string& utf8);

static std::string escape_json(const std::string& value) {
	std::string out;
	for (size_t i = 0; i < value.size(); ++i) {
		unsigned char c = (unsigned char)value[i];
		switch (c) { case '\\': out += "\\\\"; break; case '\"': out += "\\\""; break; case '\n': out += "\\n"; break; case '\r': out += "\\r"; break; case '\t': out += "\\t"; break;
		default: if (c < 0x20) { char b[7]; sprintf_s(b, "\\u%04x", c); out += b; } else out += (char)c; }
	}
	return out;
}
static size_t value_start(const std::string& json, const char* key) {
	std::string marker = std::string("\"") + key + "\""; size_t p = json.find(marker);
	if (p == std::string::npos || (p = json.find(':', p + marker.size())) == std::string::npos) return std::string::npos;
	return json.find_first_not_of(" \t\r\n", p + 1);
}
static std::string string_value(const std::string& json, const char* key, const char* fallback = "") {
	size_t p = value_start(json, key); if (p == std::string::npos || json[p] != '\"') return fallback; ++p; std::string out;
	for (; p < json.size() && json[p] != '\"'; ++p) { if (json[p] == '\\' && ++p < json.size()) { switch (json[p]) { case 'n': out += '\n'; break; case 'r': out += '\r'; break; case 't': out += '\t'; break; default: out += json[p]; } } else out += json[p]; }
	return out;
}
static int int_value(const std::string& json, const char* key, int fallback) {
	size_t p = value_start(json, key); if (p == std::string::npos) return fallback; if (json[p] == '\"') ++p;
	char* end = NULL; long result = strtol(json.c_str() + p, &end, 0); return end == json.c_str() + p ? fallback : (int)result;
}
static bool uint32_field(const std::string& json, const char* key, UINT32* value) {
	size_t p=value_start(json,key); if(p==std::string::npos) return false; if(json[p]=='"') ++p; if(json[p]=='-') return false;
	char* end=NULL; unsigned long parsed=strtoul(json.c_str()+p,&end,0); if(end==json.c_str()+p || parsed>0xffffffffUL) return false; *value=(UINT32)parsed; return true;
}
static bool bool_value(const std::string& json, const char* key, bool fallback) {
	size_t p = value_start(json, key); if (p == std::string::npos) return fallback;
	return json.compare(p, 4, "true") == 0 ? true : (json.compare(p, 5, "false") == 0 ? false : fallback);
}
static std::string id_value(const std::string& json) {
	size_t p = value_start(json, "id"); if (p == std::string::npos) return "null"; size_t end = p;
	if (json[p] == '\"') { end = json.find('\"', p + 1); if (end != std::string::npos) ++end; }
	else while (end < json.size() && json[end] != ',' && json[end] != '}') ++end;
	return json.substr(p, end - p);
}
static std::string hex_value(UINT32 value, int digits = 8);
static std::string status_text(const char* reason = NULL, int used = -1) {
	char b[256]; sprintf_s(b, "{\\\"machine\\\":\\\"pc98\\\",\\\"frame\\\":%ld,\\\"state\\\":\\\"%s\\\",\\\"running\\\":%s", InterlockedCompareExchange(&frame_number, 0, 0), arcl_mcp_is_running() ? "running" : "paused", arcl_mcp_is_running() ? "true" : "false");
	std::string out(b); if (used >= 0) { sprintf_s(b, ",\\\"frames_used\\\":%d", used); out += b; } if (reason) out += std::string(",\\\"stop_reason\\\":\\\"") + reason + "\\\""; return out + "}";
}
static bool ranges_overlap(UINT32 left, UINT length, UINT32 right, UINT rightLength) {
	UINT64 lEnd=(UINT64)left+length, rEnd=(UINT64)right+rightLength;
	return (UINT64)left<rEnd && (UINT64)right<lEnd;
}
static void record_breakpoint(const Breakpoint& bp, UINT32 address, UINT length, bool write) {
	if(!break_hit.hit) { break_hit.hit=true; break_hit.id=bp.id; break_hit.type=bp.type; break_hit.address=address; break_hit.length=length; break_hit.write=write; }
}
static void check_execute_breakpoint() {
	UINT32 address=CS_BASE+CPU_EIP;
	for(size_t i=0;i<breakpoints.size();++i) if(breakpoints[i].type=="exec" && ranges_overlap(address,1,breakpoints[i].address,breakpoints[i].length)) { record_breakpoint(breakpoints[i],address,1,false); return; }
}
static std::string break_hit_text() {
	if(!break_hit.hit) return std::string();
	std::string detail="{\"id\":"+std::to_string(break_hit.id)+",\"type\":\""+break_hit.type+"\",\"address\":\"0x"+hex_value(break_hit.address)+"\",\"length\":"+std::to_string(break_hit.length);
	if(break_hit.type=="exec") detail+=",\"description\":\"execution breakpoint hit at 0x"+hex_value(break_hit.address)+"\"";
	else detail+=std::string(",\"description\":\"memory ")+(break_hit.write?"write":"read")+" watchpoint hit at 0x"+hex_value(break_hit.address)+" for "+std::to_string(break_hit.length)+" byte(s)\"";
	return detail+"}";
}
static std::string breakpoints_text() {
	std::string out="{\"breakpoints\":[";
	for(size_t i=0;i<breakpoints.size();++i) { if(i) out+=","; const Breakpoint& bp=breakpoints[i]; out+="{\"id\":"+std::to_string(bp.id)+",\"type\":\""+bp.type+"\",\"address\":\"0x"+hex_value(bp.address)+"\",\"length\":"+std::to_string(bp.length)+"}"; }
	return out+"]}";
}
static void audio_begin(UINT threshold) { audio_stats=AudioStats(); audio_stats.active=true; audio_stats.threshold=threshold; }
static std::string audio_stats_text(const std::string& path, UINT64 bytes) {
	double rms=audio_stats.frames ? sqrt((double)audio_stats.sum_squares/(double)(audio_stats.frames*2)) : 0.0;
	char value[64]; sprintf_s(value,"%.3f",rms);
	std::string out="{\"path\":\""+escape_json(path)+"\",\"format\":\"wav\",\"sample_rate\":"+std::to_string(soundcfg.rate)+",\"channels\":2,\"frames\":"+std::to_string(audio_stats.frames)+",\"samples\":"+std::to_string(audio_stats.frames*2)+",\"bytes\":"+std::to_string(bytes)+",\"peak\":"+std::to_string(audio_stats.peak)+",\"rms\":"+value+",\"silent\":"+(audio_stats.first_non_silent<0?"true":"false")+",\"first_non_silent_sample\":"+std::to_string(audio_stats.first_non_silent)+",\"recording\":false";
	return out+"}";
}
static std::string result(const std::string& id, const std::string& text) { return "{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"" + escape_json(text) + "\"}]}}"; }
static std::string error(const std::string& id, const char* text) { return "{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"error\":{\"code\":-32602,\"message\":\"" + escape_json(text) + "\"}}"; }
static int tool_layer(const std::string& name) {
	if(name=="arcl_screenshot"||name=="arcl_input_state"||name=="arcl_key"||name=="arcl_type"||name=="arcl_mouse"||name=="arcl_joypad"||name=="arcl_clear_input"||name=="arcl_input_macro"||name=="arcl_audio_record") return 0;
	if(name=="arcl_console_read"||name=="arcl_host_dir"||name=="arcl_mount"||name=="arcl_command") return 1;
	if(name=="arcl_registers"||name=="arcl_read_mem"||name=="arcl_write_mem"||name=="arcl_write_registers"||name=="arcl_disasm"||name=="arcl_stack"||name=="arcl_breakpoint"||name=="arcl_step") return 2;
	if(name=="arcl_video"||name=="arcl_palette"||name=="arcl_sprites"||name=="arcl_dma"||name=="arcl_irq"||name=="arcl_vram"||name.find("pc98_")==0) return 3;
	if(name=="arcl_snapshot"||name=="arcl_rewind"||name=="arcl_speed") return 4;
	return -1;
}
static bool tool_visible(const std::string& name) { int layer=tool_layer(name); return layer<0 || layer<=enabled_layer; }

static std::string hex_value(UINT32 value, int digits) {
	char b[16]; sprintf_s(b, "%0*X", digits, value); return b;
}
static std::string json_hex_bytes(UINT32 address, UINT length) {
	std::string out = "{\\\"address\\\":\\\"0x" + hex_value(address) + "\\\",\\\"data\\\":\\\"";
	for (UINT i = 0; i < length; ++i) out += hex_value(memp_read8(address + i), 2);
	return out + "\\\"," + status_text().substr(1);
}
static bool parse_hex_bytes(const std::string& value, std::vector<UINT8>& bytes) {
	if (value.empty() || (value.size() & 1)) return false;
	bytes.clear();
	for (size_t i = 0; i < value.size(); i += 2) {
		char pair[3] = { value[i], value[i + 1], 0 }; char* end = NULL;
		long v = strtol(pair, &end, 16); if (end != pair + 2 || v < 0 || v > 255) return false;
		bytes.push_back((UINT8)v);
	}
	return true;
}
static std::string registers_text() {
	char b[512];
	sprintf_s(b, "{\\\"eax\\\":\\\"0x%08X\\\",\\\"ebx\\\":\\\"0x%08X\\\",\\\"ecx\\\":\\\"0x%08X\\\",\\\"edx\\\":\\\"0x%08X\\\",\\\"esi\\\":\\\"0x%08X\\\",\\\"edi\\\":\\\"0x%08X\\\",\\\"ebp\\\":\\\"0x%08X\\\",\\\"esp\\\":\\\"0x%08X\\\",\\\"eip\\\":\\\"0x%08X\\\",\\\"cs\\\":\\\"0x%04X\\\",\\\"ds\\\":\\\"0x%04X\\\",\\\"es\\\":\\\"0x%04X\\\",\\\"ss\\\":\\\"0x%04X\\\",\\\"eflags\\\":\\\"0x%08X\\\",",
		CPU_EAX, CPU_EBX, CPU_ECX, CPU_EDX, CPU_ESI, CPU_EDI, CPU_EBP, CPU_ESP, CPU_EIP, CPU_CS, CPU_DS, CPU_ES, CPU_SS, CPU_STATSAVE.cpu_regs.eflags.d);
	return std::string(b) + status_text().substr(1);
}
static std::string input_state_text() {
	std::string out = "{\\\"keys\\\":["; bool first = true;
	for (int i = 0; i < 128; ++i) if (held_keys[i]) { if (!first) out += ','; out += std::to_string(i); first = false; }
	return out + "],\\\"mouse\\\":{\\\"x\\\":" + std::to_string(mouseif.x) + ",\\\"y\\\":" + std::to_string(mouseif.y) + ",\\\"buttons\\\":" + std::to_string(mouseif.b) + "},\\\"joypad_held\\\":" + std::to_string(keystat_getarcljoy()) + "," + status_text().substr(1);
}
static int ascii_scan(unsigned char c, bool* shift) {
	*shift = false;
	if (c >= 'a' && c <= 'z') { static const int a[] = {0x1d,0x2d,0x2b,0x1f,0x12,0x20,0x21,0x22,0x17,0x23,0x24,0x25,0x2f,0x2e,0x18,0x19,0x10,0x13,0x1e,0x14,0x16,0x2c,0x11,0x2a,0x15,0x29}; return a[c-'a']; }
	if (c >= 'A' && c <= 'Z') { int key=ascii_scan(c + ('a'-'A'), shift); *shift = true; return key; }
	if (c >= '1' && c <= '9') return c - '0'; if (c == '0') return 0x0a;
	switch(c) { case ' ': return 0x34; case '\r': case '\n': return 0x1c; case '\t': return 0x0f; case '-': return 0x0b; case ',': return 0x30; case '.': return 0x31; case '/': return 0x32; case '_': *shift=true; return 0x33; case ':': return 0x27; case ';': return 0x26; case '@': return 0x1a; case '[': return 0x1b; case ']': return 0x28; case '!': *shift=true; return 0x01; case '?': *shift=true; return 0x32; default: return -1; }
}
static bool type_ascii(const std::string& value, UINT* frames) {
	*frames = 0;
	for (size_t i = 0; i < value.size(); ++i) { bool shift=false; int key=ascii_scan((unsigned char)value[i],&shift); if(key<0) return false; if(shift) keystat_senddata(0x70); keystat_senddata((REG8)key); arcl_mcp_execute_frames(1); keystat_senddata((REG8)(key|0x80)); if(shift) keystat_senddata(0xf0); ++*frames; }
	return true;
}
static bool type_text(const std::string& value, UINT* frames) {
	bool ascii_only=true;
	for(size_t i=0;i<value.size();++i) if((unsigned char)value[i]>=0x80) { ascii_only=false; break; }
	if(ascii_only) return type_ascii(value,frames);
	if(!np2oscfg.knjpaste || !arcl_mcp_queue_utf8_text(value.c_str())) return false;
	*frames=0;
	while(arcl_mcp_utf8_text_pending() && *frames<36000) { arcl_mcp_execute_frames(1); ++*frames; }
	if(arcl_mcp_utf8_text_pending()) return false;
	/* Drain the keyboard controller after the auto-key queue has closed. */
	arcl_mcp_execute_frames(2); *frames+=2;
	return true;
}
static std::string console_text() {
	std::string out="{\\\"encoding\\\":\\\"UTF-8\\\",\\\"lines\\\":[";
	for (int row=0; row<25; ++row) {
		if(row) out+=","; std::string sjis;
		for(int col=0; col<80; ++col) {
			UINT jis=memp_read8(0xa0000+(row*80+col)*2) | (memp_read8(0xa0000+(row*80+col)*2+1)<<8);
			jis &= 0x7f7f;
			if(jis>=0x20 && jis<0x7f) sjis += (char)jis;
			else if((jis&0xff00)>=0x2100 && (jis&0xff00)<=0x7e00 && (jis&0xff)>=0x21 && (jis&0xff)<=0x7e) { UINT code=jis2sjis(jis); sjis += (char)(code>>8); sjis += (char)code; }
			else sjis += ' ';
		}
		while(!sjis.empty() && sjis[sjis.size()-1]==' ') sjis.resize(sjis.size()-1);
		UINT length=codecnv_sjistoutf8(NULL,0,sjis.data(),(UINT)sjis.size()); std::string line(length,'\0');
		if(length) codecnv_sjistoutf8(&line[0],length,sjis.data(),(UINT)sjis.size());
		out += "\\\""+escape_json(line)+"\\\"";
	}
	return out+"],"+status_text().substr(1);
}

static const char* tools =
"[{\"name\":\"arcl_status\",\"description\":\"Common (arcl) Control. Return PC-98 state for the Observe-Think-Act loop.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
"{\"name\":\"arcl_run\",\"description\":\"Common (arcl) Control. Run up to exact frames, optionally stopping when console text or a breakpoint matches.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"frames\":{\"type\":\"integer\",\"minimum\":1},\"text_match\":{\"type\":\"string\"},\"until_break\":{\"type\":\"boolean\"}},\"required\":[\"frames\"]}},"
"{\"name\":\"arcl_pause\",\"description\":\"Common (arcl) Control. Pause the emulator.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
"{\"name\":\"arcl_resume\",\"description\":\"Common (arcl) Control. Resume continuous execution.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
"{\"name\":\"arcl_reset\",\"description\":\"Common (arcl) Control. Reset the PC-98.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
"{\"name\":\"arcl_save_state\",\"description\":\"Common (arcl) Control. Save a named persistent state slot.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"slot\":{\"type\":\"string\"}},\"required\":[\"slot\"]}},"
"{\"name\":\"arcl_load_state\",\"description\":\"Common (arcl) Control. Load a named persistent state slot.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"slot\":{\"type\":\"string\"}},\"required\":[\"slot\"]}},"
"{\"name\":\"arcl_key\",\"description\":\"Common (arcl) Action, L0. Send PC-98 scan code 0..127 with press/release/tap.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"key\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":127},\"action\":{\"type\":\"string\",\"enum\":[\"press\",\"release\",\"tap\"]},\"frames\":{\"type\":\"integer\",\"minimum\":1}},\"required\":[\"key\",\"action\"]}},"
"{\"name\":\"arcl_clear_input\",\"description\":\"Common (arcl) Action, L0. Release all PC-98 keys.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
"{\"name\":\"arcl_screenshot\",\"description\":\"Common (arcl) Observation, L0. Capture, crop, nearest-neighbor scale, and optionally inline a PC-98 frame BMP.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"x\":{\"type\":\"integer\"},\"y\":{\"type\":\"integer\"},\"w\":{\"type\":\"integer\"},\"h\":{\"type\":\"integer\"},\"scale\":{\"type\":\"integer\",\"minimum\":1},\"grid\":{\"type\":\"boolean\"},\"path\":{\"type\":\"string\"},\"inline\":{\"type\":\"boolean\"}}}},"
"{\"name\":\"arcl_audio_record\",\"description\":\"Common (arcl) Observation, L0. Advance the machine for frames while recording mixer output to WAV and returning peak/RMS/silence metrics.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"frames\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":36000},\"path\":{\"type\":\"string\"},\"silence_threshold\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":32767}},\"required\":[\"frames\"]}},""{\"name\":\"arcl_input_state\",\"description\":\"Common (arcl) Observation, L0. Return held keys and mouse state.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
"{\"name\":\"arcl_type\",\"description\":\"Common (arcl) Action, L0. Type UTF-8 text. Non-ASCII PC-98 text uses the configured Kanji-paste mode.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"text\":{\"type\":\"string\"}},\"required\":[\"text\"]}},"
"{\"name\":\"arcl_mouse\",\"description\":\"Common (arcl) Action, L0. Set PC-98 mouse position and button bitmask.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"x\":{\"type\":\"integer\"},\"y\":{\"type\":\"integer\"},\"buttons\":{\"type\":\"integer\"}}}},"
"{\"name\":\"arcl_joypad\",\"description\":\"Common (arcl) Action, L0. Set the PC-98 virtual joystick active-high bitmask (up=1, down=2, left=4, right=8, button1=16, button2=32).\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"held\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":63}},\"required\":[\"held\"]}},"
"{\"name\":\"arcl_console_read\",\"description\":\"Common (arcl) Observation, L1. Decode PC-98 text VRAM into UTF-8 console lines.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
"{\"name\":\"arcl_host_dir\",\"description\":\"Common (arcl) Observation, L1. List the configured host-drive root only.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
"{\"name\":\"arcl_command\",\"description\":\"Common (arcl) Action, L1. Type a command, press Enter, run a fixed number of frames, and return UTF-8 console text.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"command\":{\"type\":\"string\"},\"frames\":{\"type\":\"integer\",\"minimum\":1}},\"required\":[\"command\"]}},"
"{\"name\":\"arcl_mount\",\"description\":\"Common (arcl) Action, L1. Insert/eject/list floppy or HDD images.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\"},\"kind\":{\"type\":\"string\"},\"drive\":{\"type\":\"integer\"},\"path\":{\"type\":\"string\"},\"read_only\":{\"type\":\"boolean\"}}}},"
"{\"name\":\"arcl_snapshot\",\"description\":\"Common (arcl) Control, L4. Save or load a named experiment snapshot.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\"},\"slot\":{\"type\":\"string\"}},\"required\":[\"action\",\"slot\"]}},"
"{\"name\":\"arcl_rewind\",\"description\":\"Common (arcl) Control, L4. Rewind the MCP-driven frame-history ring; configure, clear, or inspect its bounded history.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"enum\":[\"rewind\",\"configure\",\"clear\",\"status\"]},\"frames\":{\"type\":\"integer\",\"minimum\":1},\"capacity\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":600}}}},"
"{\"name\":\"arcl_speed\",\"description\":\"Common (arcl) Control, L4. Get or set continuous emulation speed as a realtime percentage; fixed-frame tools remain deterministic.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"percent\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":8000}}}},"
"{\"name\":\"arcl_registers\",\"description\":\"Common (arcl) Observation, L2. Return IA-32 CPU registers.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
"{\"name\":\"arcl_write_registers\",\"description\":\"Common (arcl) Action, L2. Change selected general IA-32 registers, EIP, or EFLAGS.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"eax\":{\"type\":\"integer\"},\"ebx\":{\"type\":\"integer\"},\"ecx\":{\"type\":\"integer\"},\"edx\":{\"type\":\"integer\"},\"esi\":{\"type\":\"integer\"},\"edi\":{\"type\":\"integer\"},\"ebp\":{\"type\":\"integer\"},\"esp\":{\"type\":\"integer\"},\"eip\":{\"type\":\"integer\"},\"eflags\":{\"type\":\"integer\"}}}},"
"{\"name\":\"arcl_read_mem\",\"description\":\"Common (arcl) Observation, L2. Read physical memory.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"address\":{\"type\":\"integer\"},\"length\":{\"type\":\"integer\"}},\"required\":[\"address\",\"length\"]}},"
"{\"name\":\"arcl_write_mem\",\"description\":\"Common (arcl) Action, L2. Write physical memory as hexadecimal bytes.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"address\":{\"type\":\"integer\"},\"data\":{\"type\":\"string\"}},\"required\":[\"address\",\"data\"]}},"
"{\"name\":\"arcl_disasm\",\"description\":\"Common (arcl) Observation, L2. Disassemble IA-32 code.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"address\":{\"type\":\"integer\"},\"count\":{\"type\":\"integer\"}}}},"
"{\"name\":\"arcl_stack\",\"description\":\"Common (arcl) Observation, L2. Read the current stack.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"count\":{\"type\":\"integer\"}}}},"
"{\"name\":\"arcl_breakpoint\",\"description\":\"Common (arcl) Action, L2. Add, remove, clear, or list execution and memory watchpoints.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"enum\":[\"add\",\"remove\",\"clear\",\"list\"]},\"id\":{\"type\":\"integer\"},\"type\":{\"type\":\"string\",\"enum\":[\"exec\",\"read\",\"write\",\"access\"]},\"address\":{\"type\":\"integer\"},\"length\":{\"type\":\"integer\",\"minimum\":1}}}},"
"{\"name\":\"arcl_step\",\"description\":\"Common (arcl) Action, L2. Execute one or more IA-32 instructions and stop at an instruction boundary.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"count\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":100000}}}},"
"{\"name\":\"arcl_video\",\"description\":\"Common (arcl) Observation, L3. Return decoded PC-98 display-controller state.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
"{\"name\":\"arcl_sprites\",\"description\":\"Common (arcl) Observation, L3. Report PC-98 sprite/BG-engine availability and the decoded planar-VRAM alternative.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
"{\"name\":\"arcl_palette\",\"description\":\"Common (arcl) Observation, L3. Return active PC-98 palette entries.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
"{\"name\":\"arcl_dma\",\"description\":\"Common (arcl) Observation, L3. Return DMA channels.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
"{\"name\":\"arcl_irq\",\"description\":\"Common (arcl) Observation, L3. Return PIC interrupt state.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
"{\"name\":\"arcl_vram\",\"description\":\"Common (arcl) Observation, L3. Read PC-98 VRAM.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"address\":{\"type\":\"integer\"},\"length\":{\"type\":\"integer\"}}}},"
"{\"name\":\"pc98_gdc\",\"description\":\"Machine-specific (pc98) Observation, L3. Return detailed GDC state.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
"{\"name\":\"pc98_egc\",\"description\":\"Machine-specific (pc98) Observation, L3. Return detailed EGC state.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
"{\"name\":\"arcl_input_macro\",\"description\":\"Common (arcl) Action, L0. Execute ordered press/release/tap/run/type/mouse/joypad/clear steps atomically at frame boundaries.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"steps\":{\"type\":\"array\"}},\"required\":[\"steps\"]}}]";
static std::string tools_for_layers() {
	std::string out="["; bool first=true; size_t seek=0;
	while((seek=std::string(tools).find("\"name\":\"",seek))!=std::string::npos) {
		size_t nameStart=seek+8, nameEnd=std::string(tools).find('"',nameStart); if(nameEnd==std::string::npos) break; std::string name=std::string(tools).substr(nameStart,nameEnd-nameStart);
		size_t begin=std::string(tools).rfind('{',seek), end=begin; int depth=0; bool quote=false;
		for(;end<strlen(tools);++end) { char c=tools[end]; if(c=='"' && (end==0||tools[end-1]!='\\')) quote=!quote; if(!quote) { if(c=='{') ++depth; else if(c=='}' && --depth==0) { ++end; break; } } }
		if(begin==std::string::npos||end<=begin) break; if(tool_visible(name)) { if(!first) out+=','; out.append(tools+begin,end-begin); first=false; } seek=end;
	}
	return out+"]";
}
static bool safe_slot(const std::string& slot) { if (slot.empty() || slot.size() > 48) return false; for (size_t i=0;i<slot.size();++i) if (!isalnum((unsigned char)slot[i]) && slot[i]!='_' && slot[i]!='-') return false; return true; }
static bool safe_audio_name(const std::string& name) {
	if(name.empty() || name.size()>80) return false;
	for(size_t i=0;i<name.size();++i) if(!isalnum((unsigned char)name[i]) && name[i]!='_' && name[i]!='-' && name[i]!='.') return false;
	return true;
}
static std::string named_state_path(const char* dir, const std::string& slot) { char cwd[MAX_PATH]; GetCurrentDirectoryA(MAX_PATH,cwd); std::string path=std::string(cwd)+"\\"+dir; CreateDirectoryA(path.c_str(),NULL); return path+"\\"+slot+".state"; }
static std::string slot_path(const std::string& slot) { return named_state_path("arcl-states",slot); }
static void discard_rewind_entry(const RewindEntry& entry) { std::basic_string<OEMCHAR> path=oem_path(entry.path); DeleteFile(path.c_str()); }
static void clear_rewind_history() { while(!rewind_history.empty()) { discard_rewind_entry(rewind_history.front()); rewind_history.pop_front(); } }
static void capture_rewind_frame() {
	if(!server_running || rewind_loading || rewind_capacity==0) return;
	LONG frame=InterlockedCompareExchange(&frame_number,0,0);
	while(!rewind_history.empty() && rewind_history.back().frame>=frame) { discard_rewind_entry(rewind_history.back()); rewind_history.pop_back(); }
	char slot[48]; sprintf_s(slot,"frame-%010ld",frame);
	RewindEntry entry={}; entry.frame=frame; entry.path=named_state_path("arcl-rewind",slot);
	std::basic_string<OEMCHAR> path=oem_path(entry.path);
	if(statsave_save(path.c_str())!=STATFLAG_SUCCESS) return;
	memcpy(entry.keys,held_keys,sizeof(entry.keys)); entry.mouse_x=mouseif.x; entry.mouse_y=mouseif.y; entry.mouse_buttons=mouseif.b; entry.joypad=keystat_getarcljoy();
	rewind_history.push_back(entry);
	while(rewind_history.size()>rewind_capacity) { discard_rewind_entry(rewind_history.front()); rewind_history.pop_front(); }
}
static std::string rewind_status_text() {
	LONG oldest=rewind_history.empty()?InterlockedCompareExchange(&frame_number,0,0):rewind_history.front().frame;
	return "{\"entries\":"+std::to_string(rewind_history.size())+",\"capacity\":"+std::to_string(rewind_capacity)+",\"oldest_frame\":"+std::to_string(oldest)+",\"mcp_frames_only\":true}";
}
static std::string rewind_result_text(const char* reason = NULL, int used = -1) {
	std::string out=rewind_status_text(); out.resize(out.size()-1);
	return out+","+status_text(reason,used).substr(1);
}
static bool rewind_frames(UINT requested, UINT* restored) {
	LONG current=InterlockedCompareExchange(&frame_number,0,0), target=current-(LONG)requested;
	if(rewind_history.empty() || target<rewind_history.front().frame) return false;
	size_t selected=rewind_history.size()-1;
	while(selected>0 && rewind_history[selected].frame>target) --selected;
	RewindEntry entry=rewind_history[selected]; std::basic_string<OEMCHAR> path=oem_path(entry.path);
	rewind_loading=true; int rc=statsave_load(path.c_str()); rewind_loading=false;
	if(rc!=STATFLAG_SUCCESS) return false;
	memcpy(held_keys,entry.keys,sizeof(held_keys)); mouseif.x=entry.mouse_x; mouseif.y=entry.mouse_y; mouseif.b=entry.mouse_buttons; keystat_setarcljoy(entry.joypad);
	InterlockedExchange(&frame_number,entry.frame);
	while(rewind_history.size()>selected+1) { discard_rewind_entry(rewind_history.back()); rewind_history.pop_back(); }
	*restored=(UINT)(current-entry.frame); return true;
}
static std::string audio_path(const std::string& name) {
	char cwd[MAX_PATH]; GetCurrentDirectoryA(MAX_PATH,cwd); std::string dir=std::string(cwd)+"\\arcl-audio"; CreateDirectoryA(dir.c_str(),NULL); return dir+"\\"+name;
}
static std::string default_screenshot_path() { char temp[MAX_PATH], name[80]; GetTempPathA(MAX_PATH,temp); sprintf_s(name,"np21w-arcl-%lu-%ld.bmp",GetCurrentProcessId(),InterlockedCompareExchange(&frame_number,0,0)); return std::string(temp)+name; }
static std::basic_string<OEMCHAR> oem_path(const std::string& utf8) {
#if defined(_UNICODE)
	const int length = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, NULL, 0);
	std::basic_string<OEMCHAR> result(length, 0);
	if (length) {
		MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, &result[0], length);
		result.resize(length - 1);
	}
	return result;
#else
	return utf8;
#endif
}
static std::string utf8_text(const OEMCHAR* native) {
#if defined(_UNICODE)
	if(!native || !native[0]) return std::string();
	int length=WideCharToMultiByte(CP_UTF8,0,native,-1,NULL,0,NULL,NULL); if(length<2) return std::string();
	std::string result(length,0); WideCharToMultiByte(CP_UTF8,0,native,-1,&result[0],length,NULL,NULL); result.resize(length-1); return result;
#else
	return native ? native : "";
#endif
}
static bool host_dir_text(std::string* output) {
	if(!np2cfg.hdrvenable || !np2cfg.hdrvroot[0]) return false;
	std::basic_string<OEMCHAR> pattern(np2cfg.hdrvroot); if(pattern[pattern.size()-1]!=OEMTEXT('\\') && pattern[pattern.size()-1]!=OEMTEXT('/')) pattern+=OEMTEXT("\\"); pattern+=OEMTEXT("*");
	WIN32_FIND_DATA data; HANDLE find=FindFirstFile(pattern.c_str(),&data); if(find==INVALID_HANDLE_VALUE) return false;
	std::string out="{\\\"root\\\":\\\""+escape_json(utf8_text(np2cfg.hdrvroot))+"\\\",\\\"entries\\\":["; bool first=true; UINT count=0;
	do { if(!lstrcmp(data.cFileName,OEMTEXT(".")) || !lstrcmp(data.cFileName,OEMTEXT(".."))) continue; if(count++>=256) break; if(!first) out+=","; first=false; UINT64 size=((UINT64)data.nFileSizeHigh<<32)|data.nFileSizeLow; out+="{\\\"name\\\":\\\""+escape_json(utf8_text(data.cFileName))+"\\\",\\\"directory\\\":"+((data.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)?"true":"false")+",\\\"size\\\":"+std::to_string(size)+"}"; } while(FindNextFile(find,&data));
	FindClose(find); *output=out+"],\\\"truncated\\\":"+(count>256?"true":"false")+"}"; return true;
}
static std::string mount_list_text() {
	std::string out="{\\\"floppy\\\":[";
	for(int i=0;i<4;++i) { if(i) out+=","; bool attached=fddfile[i].fname[0]!=0; out+="{\\\"drive\\\":"+std::to_string(i)+",\\\"attached\\\":"+(attached?"true":"false")+",\\\"read_only\\\":"+((fddfile[i].ro||fddfile[i].protect)?"true":"false"); if(attached) out+=",\\\"path\\\":\\\""+escape_json(utf8_text(fddfile[i].fname))+"\\\""; out+="}"; }
	out+="],\\\"hdd\\\":[";
	for(int i=0;i<4;++i) { if(i) out+=","; const OEMCHAR* path=diskdrv_getsxsi((REG8)i); bool attached=path&&path[0]; out+="{\\\"drive\\\":"+std::to_string(i)+",\\\"attached\\\":"+(attached?"true":"false"); if(attached) out+=",\\\"path\\\":\\\""+escape_json(utf8_text(path))+"\\\""; out+="}"; }
	return out+"]}";
}
static UINT32 le32(const std::vector<UINT8>& data, size_t offset) { return (UINT32)data[offset] | ((UINT32)data[offset+1]<<8) | ((UINT32)data[offset+2]<<16) | ((UINT32)data[offset+3]<<24); }
static UINT16 le16(const std::vector<UINT8>& data, size_t offset) { return (UINT16)(data[offset] | (data[offset+1]<<8)); }
static void put16(std::vector<UINT8>& data, size_t offset, UINT16 value) { data[offset]=(UINT8)value; data[offset+1]=(UINT8)(value>>8); }
static void put32(std::vector<UINT8>& data, size_t offset, UINT32 value) { for(int i=0;i<4;++i) data[offset+i]=(UINT8)(value>>(i*8)); }
static bool file_read_all(const std::basic_string<OEMCHAR>& path, std::vector<UINT8>& data) {
	HANDLE h=CreateFile(path.c_str(),GENERIC_READ,FILE_SHARE_READ,NULL,OPEN_EXISTING,0,NULL); if(h==INVALID_HANDLE_VALUE) return false;
	DWORD length=GetFileSize(h,NULL); if(length==INVALID_FILE_SIZE || length>16*1024*1024) { CloseHandle(h); return false; }
	data.resize(length); DWORD got=0; bool ok=ReadFile(h,data.data(),length,&got,NULL)!=FALSE && got==length; CloseHandle(h); return ok;
}
static bool file_write_all(const std::basic_string<OEMCHAR>& path, const std::vector<UINT8>& data) {
	HANDLE h=CreateFile(path.c_str(),GENERIC_WRITE,0,NULL,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,NULL); if(h==INVALID_HANDLE_VALUE) return false;
	DWORD put=0; bool ok=WriteFile(h,data.data(),(DWORD)data.size(),&put,NULL)!=FALSE && put==data.size(); CloseHandle(h); return ok;
}
static std::string base64_encode(const std::vector<UINT8>& data) {
	static const char table[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"; std::string out; out.reserve(((data.size()+2)/3)*4);
	for(size_t i=0;i<data.size();i+=3) { UINT n=(UINT)data[i]<<16; if(i+1<data.size()) n|=(UINT)data[i+1]<<8; if(i+2<data.size()) n|=data[i+2]; out+=table[(n>>18)&63]; out+=table[(n>>12)&63]; out+=i+1<data.size()?table[(n>>6)&63]:'='; out+=i+2<data.size()?table[n&63]:'='; }
	return out;
}
static bool crop_scale_bmp(const std::basic_string<OEMCHAR>& path, int x, int y, int width, int height, int scale, bool grid, int* resultW, int* resultH) {
	std::vector<UINT8> source; if(!file_read_all(path,source) || source.size()<62 || source[0]!='B' || source[1]!='M' || le32(source,14)!=40) return false;
	int bitCount=(int)le16(source,28); if(bitCount!=1 && bitCount!=4 && bitCount!=8 && bitCount!=24) return false;
	int sourceW=(int)le32(source,18), sourceH=(int)le32(source,22); UINT32 pixels=le32(source,10); if(sourceW<1||sourceH<1||pixels>=source.size()) return false;
	UINT32 paletteColors=(bitCount<24)?le32(source,46):0; if(bitCount<24 && paletteColors==0) paletteColors=(UINT32)1<<bitCount; UINT32 paletteBase=54;
	if(width==0) width=sourceW-x; if(height==0) height=sourceH-y;
	if(x<0||y<0||width<1||height<1||x+width>sourceW||y+height>sourceH||scale<1||scale>16) return false;
	int outW=width*scale, outH=height*scale; if(outW>8192||outH>8192) return false; UINT32 sourceStride=(UINT32)(((UINT64)sourceW*bitCount+31)/32*4), outStride=(UINT32)((outW*3+3)&~3); UINT64 dataSize=(UINT64)outStride*outH; if(dataSize>16*1024*1024 || pixels+(UINT64)sourceStride*sourceH>source.size()) return false;
	if(bitCount<24 && paletteBase+paletteColors*4>pixels) return false;
	std::vector<UINT8> output(54+(size_t)dataSize,0); output[0]='B'; output[1]='M'; put32(output,2,(UINT32)output.size()); put32(output,10,54); put32(output,14,40); put32(output,18,(UINT32)outW); put32(output,22,(UINT32)outH); put16(output,26,1); put16(output,28,24); put32(output,34,(UINT32)dataSize);
	for(int oy=0;oy<outH;++oy) {
		int sy=y+oy/scale; UINT8* dst=&output[54+(outH-1-oy)*outStride]; UINT32 rowBase=pixels+(sourceH-1-sy)*sourceStride;
		for(int ox=0;ox<outW;++ox) {
			int sx=x+ox/scale; UINT8 b,g,r;
			if(bitCount==24) { UINT32 p=rowBase+sx*3; b=source[p]; g=source[p+1]; r=source[p+2]; }
			else {
				UINT32 idx;
				if(bitCount==1) idx=(source[rowBase+(sx>>3)]&(0x80>>(sx&7)))?1:0;
				else if(bitCount==4) { UINT8 byteVal=source[rowBase+(sx>>1)]; idx=(sx&1)?(byteVal&0x0F):(byteVal>>4); }
				else idx=source[rowBase+sx];
				UINT32 palette=paletteBase+idx*4; b=source[palette]; g=source[palette+1]; r=source[palette+2];
			}
			if(grid && ((ox%(8*scale)==0)||(oy%(8*scale)==0))) b=g=r=0;
			dst[ox*3]=b; dst[ox*3+1]=g; dst[ox*3+2]=r;
		}
	}
	*resultW=outW; *resultH=outH; return file_write_all(path,output);
}
static bool macro_steps(const std::string& request, std::vector<std::string>& steps) {
	size_t p=value_start(request,"steps"); if(p==std::string::npos||request[p]!='[') return false; ++p;
	while(p<request.size()) { while(p<request.size() && (isspace((unsigned char)request[p])||request[p]==',')) ++p; if(p>=request.size()||request[p]==']') return !steps.empty(); if(request[p]!='{') return false; size_t begin=p; int depth=0; bool quote=false; for(;p<request.size();++p) { char c=request[p]; if(c=='"' && (p==0||request[p-1]!='\\')) quote=!quote; if(!quote) { if(c=='{') ++depth; else if(c=='}' && --depth==0) { ++p; steps.push_back(request.substr(begin,p-begin)); break; } } } if(steps.size()>256) return false; }
	return false;
}
static std::string run_input_macro(const std::string& id, const std::string& request) {
	std::vector<std::string> steps; if(!macro_steps(request,steps)) return error(id,"steps must be a non-empty array of at most 256 action objects"); UINT frames=0; size_t applied=0;
	for(;applied<steps.size();++applied) { const std::string& step=steps[applied]; std::string action=string_value(step,"action"); int key=int_value(step,"key",-1), n=int_value(step,"frames",1);
		if(action=="run") { if(n<1||n>36000) break; arcl_mcp_execute_frames((UINT)n); frames+=(UINT)n; }
		else if(action=="press"||action=="release"||action=="tap") { if(key<0||key>127) break; if(action=="press") { keystat_senddata((REG8)key); held_keys[key]=true; } else if(action=="release") { keystat_senddata((REG8)(key|0x80)); held_keys[key]=false; } else { if(n<1||n>36000) break; keystat_senddata((REG8)key); held_keys[key]=true; arcl_mcp_execute_frames((UINT)n); frames+=(UINT)n; keystat_senddata((REG8)(key|0x80)); held_keys[key]=false; } }
		else if(action=="type") { UINT used=0; if(!type_text(string_value(step,"text"),&used)) break; frames+=used; }
		else if(action=="joypad") { int held=int_value(step,"held",-1); if(held<0||held>63) break; keystat_setarcljoy((REG8)held); }
		else if(action=="mouse") { int x=int_value(step,"x",mouseif.x), y=int_value(step,"y",mouseif.y), buttons=int_value(step,"buttons",mouseif.b); if(x<-32768||x>32767||y<-32768||y>32767||buttons<0||buttons>7) break; mouseif.x=(SINT16)x; mouseif.y=(SINT16)y; mouseif.b=(UINT8)buttons; }
		else if(action=="clear") { for(int i=0;i<128;++i) { keystat_forcerelease((REG8)i); held_keys[i]=false; } }
		else break;
	}
	std::string detail="{\\\"steps_applied\\\":"+std::to_string(applied)+",\\\"completed\\\":"+(applied==steps.size()?"true":"false")+",\\\"frames_used\\\":"+std::to_string(frames)+","+status_text().substr(1); return result(id,detail);
}
static UINT step_instructions(UINT count) {
	UINT used=0; break_hit=BreakHit(); watch_execution=true;
	for(;used<count;++used) {
		check_execute_breakpoint();
		BOOL frameCompleted=FALSE;
		if(break_hit.hit || !arcl_mcp_execute_instruction(&frameCompleted)) break;
		if(break_hit.hit) break;
	}
	watch_execution=false;
	return used;
}
static std::string tool_call(const std::string& id, const std::string& request) {
	std::string name=string_value(request,"name");
	if(!tool_visible(name)) return error(id,"tool is not enabled by --mcp-layers");
	if(name=="arcl_status") return result(id,status_text());
	if(name=="arcl_pause") { arcl_mcp_set_paused(TRUE); return result(id,status_text()); }
	if(name=="arcl_resume") { arcl_mcp_set_paused(FALSE); return result(id,status_text()); }
	if(name=="arcl_reset") { pccore_reset(); clear_rewind_history(); return result(id,status_text("reset")); }
	if(name=="arcl_run") { int n=int_value(request,"frames",0); std::string match=string_value(request,"text_match"); bool untilBreak=bool_value(request,"until_break",false); if(n<1||n>36000) return error(id,"frames must be between 1 and 36000"); UINT used=0; break_hit=BreakHit(); while(used<(UINT)n) { if(untilBreak && !breakpoints.empty()) { BOOL complete=FALSE; while(!complete) { check_execute_breakpoint(); if(break_hit.hit) break; watch_execution=true; if(!arcl_mcp_execute_instruction(&complete)) { watch_execution=false; return error(id,"instruction execution is unavailable with the current CPU backend"); } watch_execution=false; if(break_hit.hit) break; } if(break_hit.hit) break; ++used; } else { arcl_mcp_execute_frames(1); ++used; } if(!match.empty() && console_text().find(match)!=std::string::npos) return result(id,status_text("text_match",(int)used)); } if(break_hit.hit) return result(id,"{\\\"frames_used\\\":"+std::to_string(used)+",\\\"stop_reason\\\":\\\"breakpoint\\\",\\\"breakpoint\\\":"+break_hit_text()+","+status_text().substr(1)); return result(id,status_text("frames",(int)used)); }
	if(name=="arcl_key") { int key=int_value(request,"key",-1); std::string action=string_value(request,"action"); if(key<0||key>127) return error(id,"key must be a PC-98 scan code from 0 to 127"); if(action=="press") { keystat_senddata((REG8)key); held_keys[key]=true; } else if(action=="release") { keystat_senddata((REG8)(key|0x80)); held_keys[key]=false; } else if(action=="tap") { int n=int_value(request,"frames",1); if(n<1||n>36000) return error(id,"frames must be between 1 and 36000"); keystat_senddata((REG8)key); held_keys[key]=true; arcl_mcp_execute_frames((UINT)n); keystat_senddata((REG8)(key|0x80)); held_keys[key]=false; return result(id,status_text("tap",n)); } else return error(id,"action must be press, release, or tap"); return result(id,status_text()); }
	if(name=="arcl_type") { UINT used=0; if(!type_text(string_value(request,"text"),&used)) return error(id,"text must be supported UTF-8; non-ASCII text requires the PC-98 Kanji-paste setting"); return result(id,status_text("typed",(int)used)); }
	if(name=="arcl_mouse") { int x=int_value(request,"x",mouseif.x), y=int_value(request,"y",mouseif.y), buttons=int_value(request,"buttons",mouseif.b); if(x < -32768 || x > 32767 || y < -32768 || y > 32767 || buttons < 0 || buttons > 7) return error(id,"x/y must be signed 16-bit values and buttons must be 0..7"); mouseif.x=(SINT16)x; mouseif.y=(SINT16)y; mouseif.b=(UINT8)buttons; return result(id,input_state_text()); }
	if(name=="arcl_joypad") { int held=int_value(request,"held",-1); if(held<0||held>63) return error(id,"held must be a joystick bitmask from 0 to 63"); keystat_setarcljoy((REG8)held); return result(id,input_state_text()); }
	if(name=="arcl_input_macro") return run_input_macro(id,request);
	if(name=="arcl_clear_input") { for(int key=0;key<128;++key) { keystat_forcerelease((REG8)key); held_keys[key]=false; } return result(id,status_text()); }
	if(name=="arcl_console_read") return result(id,console_text());
	if(name=="arcl_host_dir") { std::string listing; if(!host_dir_text(&listing)) return error(id,"the Neko Project host-drive root is not enabled or cannot be listed"); return result(id,listing+","+status_text().substr(1)); }
	if(name=="arcl_command") { std::string command=string_value(request,"command"); int n=int_value(request,"frames",120); if(command.empty()||command.size()>32768||n<1||n>36000) return error(id,"command must be 1..32768 bytes and frames must be between 1 and 36000"); UINT typed=0, enter=0; if(!type_text(command,&typed)||!type_ascii("\r",&enter)) return error(id,"command text could not be injected; enable the PC-98 Kanji-paste setting for non-ASCII"); arcl_mcp_execute_frames((UINT)n); UINT used=typed+enter+(UINT)n; return result(id,"{\\\"command\\\":\\\""+escape_json(command)+"\\\",\\\"console\\\":"+console_text()+","+status_text("command",(int)used).substr(1)); }
	if(name=="arcl_mount") { std::string action=string_value(request,"action"), kind=string_value(request,"kind"), path=string_value(request,"path"); int drive=int_value(request,"drive",0); if(drive<0||drive>3 || (kind!="floppy"&&kind!="hdd")) return error(id,"kind must be floppy or hdd and drive must be 0..3"); if(action=="insert") { if(path.empty()) return error(id,"path is required for insert"); std::basic_string<OEMCHAR> native=oem_path(path); if(kind=="floppy") diskdrv_readyfdd((REG8)drive,native.c_str(),bool_value(request,"read_only",false)?1:0); else diskdrv_setsxsi((REG8)drive,native.c_str()); } else if(action=="eject") { if(kind=="floppy") fdd_eject((REG8)drive); else diskdrv_setsxsi((REG8)drive,NULL); } else if(action=="list") return result(id,mount_list_text()+","+status_text().substr(1)); else return error(id,"action must be insert, eject, or list"); return result(id,mount_list_text()+","+status_text(action.c_str()).substr(1)); }
	if(name=="arcl_snapshot") { std::string action=string_value(request,"action"), slot=string_value(request,"slot"); if(!safe_slot(slot)) return error(id,"slot must contain only letters, numbers, _ or - (maximum 48 chars)"); std::basic_string<OEMCHAR> native=oem_path(named_state_path("arcl-snapshots",slot)); int rc=(action=="save")?statsave_save(native.c_str()):((action=="load")?statsave_load(native.c_str()):-1); if(rc!=STATFLAG_SUCCESS) return error(id,"snapshot action must be save/load and state I/O must succeed"); if(action=="load") clear_rewind_history(); return result(id,status_text(action.c_str())); }
	if(name=="arcl_save_state"||name=="arcl_load_state") { std::string slot=string_value(request,"slot"); if(!safe_slot(slot)) return error(id,"slot must contain only letters, numbers, _ or - (maximum 48 chars)"); std::string path=slot_path(slot); std::basic_string<OEMCHAR> native=oem_path(path); int rc=name=="arcl_save_state"?statsave_save(native.c_str()):statsave_load(native.c_str()); if(rc!=STATFLAG_SUCCESS) return error(id,name=="arcl_save_state"?"could not save state":"could not load state"); if(name=="arcl_load_state") clear_rewind_history(); return result(id,status_text(name=="arcl_save_state"?"saved":"loaded")); }
	if(name=="arcl_rewind") { std::string action=string_value(request,"action","rewind"); if(action=="status") return result(id,rewind_result_text()); if(action=="clear") { clear_rewind_history(); return result(id,rewind_result_text("cleared")); } if(action=="configure") { int capacity=int_value(request,"capacity",-1); if(capacity<0||capacity>600) return error(id,"capacity must be between 0 and 600 frames (0 disables per-frame rewind capture)"); rewind_capacity=(size_t)capacity; while(rewind_history.size()>rewind_capacity) { discard_rewind_entry(rewind_history.front()); rewind_history.pop_front(); } return result(id,rewind_result_text("configured")); } if(action=="rewind") { int frames=int_value(request,"frames",0); UINT restored=0; if(frames<1||!rewind_frames((UINT)frames,&restored)) return error(id,"requested rewind is not available in the MCP frame-history ring"); std::string detail=rewind_status_text(); detail.resize(detail.size()-1); detail="{\"frames_rewound\":"+std::to_string(restored)+","+detail.substr(1); return result(id,detail+","+status_text("rewind",(int)restored).substr(1)); } return error(id,"action must be rewind, configure, clear, or status"); }
	if(name=="arcl_speed") { int percent=int_value(request,"percent",-1); if(percent==-1) return result(id,"{\"percent\":"+std::to_string(np2cfg.emuspeed)+","+status_text().substr(1)); if(percent<1||percent>8000) return error(id,"percent must be between 1 and 8000"); np2cfg.emuspeed=(UINT32)percent; timing_setspeed(np2cfg.emuspeed*128/100); return result(id,"{\"percent\":"+std::to_string(np2cfg.emuspeed)+","+status_text("speed").substr(1)); }
	if(name=="arcl_screenshot") { std::string path=string_value(request,"path"); if(path.empty()) path=default_screenshot_path(); std::basic_string<OEMCHAR> native=oem_path(path); SCRNSAVE image=scrnsave_create(); if(!image || scrnsave_writebmp(image,native.c_str(),SCRNSAVE_AUTO)!=SUCCESS) { if(image) scrnsave_destroy(image); return error(id,"could not capture the current frame"); } scrnsave_destroy(image); int outW=0,outH=0; if(!crop_scale_bmp(native,int_value(request,"x",0),int_value(request,"y",0),int_value(request,"w",0),int_value(request,"h",0),int_value(request,"scale",1),bool_value(request,"grid",false),&outW,&outH)) return error(id,"invalid screenshot rectangle, scale, or BMP data"); std::string details="{\\\"path\\\":\\\""+escape_json(path)+"\\\",\\\"width\\\":"+std::to_string(outW)+",\\\"height\\\":"+std::to_string(outH)+",\\\"format\\\":\\\"bmp\\\""; if(bool_value(request,"inline",true)) { std::vector<UINT8> bytes; if(!file_read_all(native,bytes)) return error(id,"could not read captured BMP"); details += ",\\\"data_base64\\\":\\\""+base64_encode(bytes)+"\\\""; } return result(id,details+","+status_text().substr(1)); }
	if(name=="arcl_audio_record") { int frames=int_value(request,"frames",0), threshold=int_value(request,"silence_threshold",0); std::string name=string_value(request,"path"); if(frames<1||frames>36000||threshold<0||threshold>32767) return error(id,"frames must be 1..36000 and silence_threshold must be 0..32767"); if(name.empty()) { char generated[64]; sprintf_s(generated,"record-%ld.wav",InterlockedCompareExchange(&frame_number,0,0)); name=generated; } if(name.size()<4 || name.substr(name.size()-4)!=".wav") name+=".wav"; if(!safe_audio_name(name)) return error(id,"path must be a simple .wav filename (letters, numbers, _, -, . only)"); std::string path=audio_path(name); std::basic_string<OEMCHAR> native=oem_path(path); audio_begin((UINT)threshold); if(sound_recstart(native.c_str())!=SUCCESS) { audio_stats.active=false; return error(id,"could not start WAV recording; sound output is unavailable"); } arcl_mcp_execute_frames((UINT)frames); sound_recstop(); audio_stats.active=false; WIN32_FILE_ATTRIBUTE_DATA info; UINT64 bytes=GetFileAttributesEx(native.c_str(),GetFileExInfoStandard,&info)?(((UINT64)info.nFileSizeHigh<<32)|info.nFileSizeLow):0; return result(id,audio_stats_text(path,bytes)+","+status_text("audio",frames).substr(1)); }	if(name=="arcl_input_state") return result(id,input_state_text());
	if(name=="arcl_registers") return result(id,registers_text());
	if(name=="arcl_write_registers") { UINT32 value; bool changed=false; if(uint32_field(request,"eax",&value)) { CPU_EAX=value; changed=true; } if(uint32_field(request,"ebx",&value)) { CPU_EBX=value; changed=true; } if(uint32_field(request,"ecx",&value)) { CPU_ECX=value; changed=true; } if(uint32_field(request,"edx",&value)) { CPU_EDX=value; changed=true; } if(uint32_field(request,"esi",&value)) { CPU_ESI=value; changed=true; } if(uint32_field(request,"edi",&value)) { CPU_EDI=value; changed=true; } if(uint32_field(request,"ebp",&value)) { CPU_EBP=value; changed=true; } if(uint32_field(request,"esp",&value)) { CPU_ESP=value; changed=true; } if(uint32_field(request,"eip",&value)) { CPU_EIP=value; changed=true; } if(uint32_field(request,"eflags",&value)) { CPU_EFLAG=value|2; changed=true; } if(!changed) return error(id,"provide at least one unsigned 32-bit general register, eip, or eflags field"); return result(id,registers_text()); }
	if(name=="arcl_read_mem" || name=="arcl_vram") { UINT32 address=(UINT32)int_value(request,"address",name=="arcl_vram" ? VRAM_B : -1); int length=int_value(request,"length",64); if(address>=0x200000 || length<1 || length>65536 || (UINT64)address+(UINT)length>0x200000) return error(id,"address or length is outside physical memory"); return result(id,json_hex_bytes(address,(UINT)length)); }
	if(name=="arcl_write_mem") { UINT32 address=(UINT32)int_value(request,"address",-1); std::vector<UINT8> bytes; if(address>=0x200000 || !parse_hex_bytes(string_value(request,"data"),bytes) || bytes.size()>65536 || (UINT64)address+bytes.size()>0x200000) return error(id,"provide physical address and 1..65536 hexadecimal bytes"); for(size_t i=0;i<bytes.size();++i) memp_write8(address+(UINT32)i,bytes[i]); return result(id,json_hex_bytes(address,(UINT)bytes.size())); }
	if(name=="arcl_disasm") { UINT32 address=(UINT32)int_value(request,"address",CPU_EIP); int count=int_value(request,"count",8); if(count<1||count>128) return error(id,"count must be between 1 and 128"); std::string lines="{\\\"lines\\\":["; for(int i=0;i<count;++i) { disasm_context_t ctx; UINT32 next=address; if(disasm(&next,&ctx)!=0) break; if(i) lines+=","; lines+="\\\""+escape_json(std::string("0x")+hex_value(address)+": "+ctx.str)+"\\\""; address=next; } return result(id,lines+"],"+status_text().substr(1)); }
	if(name=="arcl_stack") { int count=int_value(request,"count",16); if(count<1||count>1024) return error(id,"count must be between 1 and 1024"); UINT32 address=SS_BASE+(CPU_ESP & 0xffff); if(address>=0x200000) return error(id,"stack is outside physical memory"); UINT length=(UINT)min(count*2,(int)(0x200000-address)); return result(id,json_hex_bytes(address,length)); }
		if(name=="arcl_breakpoint") { std::string action=string_value(request,"action","list"); if(action=="list") return result(id,breakpoints_text()+","+status_text().substr(1)); if(action=="clear") { breakpoints.clear(); break_hit=BreakHit(); return result(id,breakpoints_text()+","+status_text("cleared").substr(1)); } if(action=="remove") { int removeId=int_value(request,"id",-1); for(std::vector<Breakpoint>::iterator it=breakpoints.begin();it!=breakpoints.end();++it) if(it->id==removeId) { breakpoints.erase(it); return result(id,breakpoints_text()+","+status_text("removed").substr(1)); } return error(id,"breakpoint id was not found"); } if(action=="add") { std::string type=string_value(request,"type"); UINT32 address; int length=int_value(request,"length",1); if((type!="exec"&&type!="read"&&type!="write"&&type!="access")||!uint32_field(request,"address",&address)||length<1||length>65536||(UINT64)address+(UINT)length>0x200000) return error(id,"add requires type, physical address, and length 1..65536 within 2 MiB"); Breakpoint bp={next_breakpoint_id++,type,address,(UINT32)length}; breakpoints.push_back(bp); return result(id,"{\\\"id\\\":"+std::to_string(bp.id)+",\\\"type\\\":\\\""+bp.type+"\\\",\\\"address\\\":\\\"0x"+hex_value(bp.address)+"\\\",\\\"length\\\":"+std::to_string(bp.length)+","+status_text("added").substr(1)); } return error(id,"action must be add, remove, clear, or list"); }
	if(name=="arcl_step") { int count=int_value(request,"count",1); if(count<1||count>100000) return error(id,"count must be between 1 and 100000"); UINT used=step_instructions((UINT)count); std::string out="{\\\"instructions_used\\\":"+std::to_string(used)+",\\\"stop_reason\\\":\\\""+(break_hit.hit?"breakpoint":"step")+"\\\""; if(break_hit.hit) out+=",\\\"breakpoint\\\":"+break_hit_text(); return result(id,out+",\\\"registers\\\":"+registers_text()+"}"); }if(name=="arcl_video") { char b[256]; sprintf_s(b,"{\\\"display\\\":%u,\\\"mode1\\\":%u,\\\"mode2\\\":%u,\\\"analog_mode\\\":%d,\\\"text_enabled\\\":%s,\\\"graphics_enabled\\\":%s,\\\"vsync\\\":%u,",gdc.display,gdc.mode1,gdc.mode2,gdc.analog,(gdcs.textdisp&GDCSCRN_ENABLE)?"true":"false",(gdcs.grphdisp&GDCSCRN_ENABLE)?"true":"false",gdc.vsync); return result(id,std::string(b)+status_text().substr(1)); }
	if(name=="arcl_palette") { std::string out="{\\\"entries\\\":["; for(int i=0;i<16;++i) { if(i) out+=","; out+="\\\"#"+hex_value(np2_pal32[NP2PAL_GRPH+i].d&0xffffff,6)+"\\\""; } return result(id,out+"],"+status_text().substr(1)); }
	if(name=="arcl_sprites") return result(id,"{\\\"supported\\\":false,\\\"reason\\\":\\\"PC-98 graphics are GDC/EGC planar VRAM and have no hardware sprite or background-object engine\\\",\\\"alternative_tools\\\":[\\\"arcl_video\\\",\\\"arcl_vram\\\",\\\"pc98_gdc\\\",\\\"pc98_egc\\\"],\\\"planar_vram\\\":[{\\\"plane\\\":\\\"blue\\\",\\\"address\\\":\\\"0x000A8000\\\"},{\\\"plane\\\":\\\"red\\\",\\\"address\\\":\\\"0x000B0000\\\"},{\\\"plane\\\":\\\"green\\\",\\\"address\\\":\\\"0x000B8000\\\"}],"+status_text().substr(1));
	if(name=="arcl_dma") { std::string out="{\\\"channels\\\":["; for(int i=0;i<8;++i) { if(i) out+=","; char b[128]; sprintf_s(b,"{\\\"channel\\\":%d,\\\"address\\\":\\\"0x%08X\\\",\\\"count\\\":%u,\\\"mode\\\":%u,\\\"masked\\\":%s}",i,dmac.dmach[i].adrs.d,dmac.dmach[i].leng.w,dmac.dmach[i].mode,dmac.dmach[i].mask?"true":"false"); out+=b; } return result(id,out+"],"+status_text().substr(1)); }
	if(name=="arcl_irq") { char b[256]; sprintf_s(b,"{\\\"master\\\":{\\\"irr\\\":%u,\\\"isr\\\":%u,\\\"imr\\\":%u},\\\"slave\\\":{\\\"irr\\\":%u,\\\"isr\\\":%u,\\\"imr\\\":%u},",pic.pi[0].irr,pic.pi[0].isr,pic.pi[0].imr,pic.pi[1].irr,pic.pi[1].isr,pic.pi[1].imr); return result(id,std::string(b)+status_text().substr(1)); }
	if(name=="pc98_gdc") { char b[320]; sprintf_s(b,"{\\\"display\\\":%u,\\\"mode1\\\":%u,\\\"mode2\\\":%u,\\\"analog\\\":%d,\\\"palnum\\\":%d,\\\"dispclock\\\":%u,\\\"vsyncclock\\\":%u,\\\"textdisp\\\":%u,\\\"grphdisp\\\":%u,",gdc.display,gdc.mode1,gdc.mode2,gdc.analog,gdc.palnum,gdc.dispclock,gdc.vsyncclock,gdcs.textdisp,gdcs.grphdisp); return result(id,std::string(b)+status_text().substr(1)); }
	if(name=="pc98_egc") { char b[320]; sprintf_s(b,"{\\\"access\\\":%u,\\\"fgbg\\\":%u,\\\"ope\\\":%u,\\\"fg\\\":%u,\\\"bg\\\":%u,\\\"shift\\\":%u,\\\"length\\\":%u,\\\"remain\\\":%u,",egc.access,egc.fgbg,egc.ope,egc.fg,egc.bg,egc.sft,egc.leng,egc.remain); return result(id,std::string(b)+status_text().substr(1)); }
	return error(id,"unknown or disabled ARCL tool");
}
static std::string dispatch(const std::string& request) {
	std::string id=id_value(request), method=string_value(request,"method");
	if(method=="initialize") return "{\"jsonrpc\":\"2.0\",\"id\":"+id+",\"result\":{\"protocolVersion\":\"2025-06-18\",\"capabilities\":{\"tools\":{}},\"serverInfo\":{\"name\":\"np21w-arcl\",\"version\":\"0.1.0\"},\"instructions\":\"PC-98 ARCL MCP. Observe with arcl_screenshot/status, act with arcl_key, then run exact frames.\"}}";
	if(method=="ping") return "{\"jsonrpc\":\"2.0\",\"id\":"+id+",\"result\":{}}";
	if(method=="tools/list") return "{\"jsonrpc\":\"2.0\",\"id\":"+id+",\"result\":{\"tools\":"+tools_for_layers()+"}}";
	if(method=="tools/call") return tool_call(id,request);
	if(method.find("notifications/")==0) return std::string();
	return error(id,"method not found");
}
static bool read_stdio_line(std::string& line) {
	HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
	if (input == NULL || input == INVALID_HANDLE_VALUE) return false;
	line.clear();
	for (;;) {
		char c;
		DWORD count = 0;
		if (!ReadFile(input, &c, 1, &count, NULL) || count == 0) return false;
		if (c == '\n') return true;
		if (c != '\r') line += c;
		if (line.size() > 1024 * 1024) return false;
	}
}
static void write_stdio_line(const std::string& line) {
	HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
	if (output == NULL || output == INVALID_HANDLE_VALUE) return;
	std::string message = line + "\n";
	DWORD written = 0;
	WriteFile(output, message.data(), (DWORD)message.size(), &written, NULL);
}
static unsigned __stdcall server_main(void*) {
	std::string line;
	while (server_running && read_stdio_line(line)) {
		if (line.empty()) continue;
		Request* request = new Request(line);
		EnterCriticalSection(&queue_lock); requests.push_back(request); LeaveCriticalSection(&queue_lock);
		WaitForSingleObject(request->done, INFINITE);
		if (!request->reply.empty()) write_stdio_line(request->reply);
		delete request;
	}
	return 0;
}
}
extern "C" void arcl_mcp_memory_access(UINT32 address, UINT length, BOOL write) {
	if(!watch_execution || break_hit.hit) return;
	for(size_t i=0;i<breakpoints.size();++i) {
		const Breakpoint& bp=breakpoints[i];
		bool matches=(bp.type=="access") || (write && bp.type=="write") || (!write && bp.type=="read");
		if(matches && ranges_overlap(address,length,bp.address,bp.length)) { record_breakpoint(bp,address,length,write!=FALSE); return; }
	}
}
extern "C" void arcl_mcp_audio_samples(const SINT32 *pcm, UINT frames) {
	if(!audio_stats.active || !pcm) return;
	for(UINT i=0;i<frames*2;++i) {
		SINT64 sample=pcm[i]; if(sample>32767) sample=32767; else if(sample<-32768) sample=-32768;
		UINT magnitude=(UINT)(sample<0?-sample:sample); if(magnitude>audio_stats.peak) audio_stats.peak=magnitude;
		audio_stats.sum_squares+=(UINT64)(sample*sample);
		if(audio_stats.first_non_silent<0 && magnitude>audio_stats.threshold) audio_stats.first_non_silent=(SINT64)i;
	}
	audio_stats.frames+=frames;
}
void arcl_mcp_capture_rewind() { capture_rewind_frame(); }
void arcl_mcp_start(int max_layer) { if(server_running) return; enabled_layer=(max_layer<0)?0:((max_layer>4)?4:max_layer); InitializeCriticalSection(&queue_lock); queue_ready=true; server_running=true; unsigned id; server_thread=(HANDLE)_beginthreadex(NULL,0,server_main,NULL,0,&id); }
void arcl_mcp_stop() { if(!server_running) return; server_running=false; if(server_thread) { WaitForSingleObject(server_thread,200); CloseHandle(server_thread); server_thread=NULL; } clear_rewind_history(); if(queue_ready) { DeleteCriticalSection(&queue_lock); queue_ready=false; } }
void arcl_mcp_poll() { if(!queue_ready) return; Request* request=NULL; EnterCriticalSection(&queue_lock); if(!requests.empty()) { request=requests.front(); requests.pop_front(); } LeaveCriticalSection(&queue_lock); if(request) { request->reply=dispatch(request->json); SetEvent(request->done); } }
void arcl_mcp_frame_advanced() { InterlockedIncrement(&frame_number); }
