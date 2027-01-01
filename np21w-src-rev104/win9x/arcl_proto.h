/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2026, manymids */
/* ARCL protocol layer for the Neko Project 21/W MCP server (spec v0.6,
 * chapter 12).  Header-only and free of Windows and emulator headers, so the
 * JSON reader/writer, the argument rules, the key table, the PNG writer and the
 * JSON-RPC dispatcher can be compiled and tested on their own.  Included only
 * by arcl_mcp.cpp (and by the out-of-tree test harness). */
#pragma once

#include <string>
#include <vector>
#include <utility>
#include <stdexcept>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>

/* compiler.h maps snprintf to _snprintf on MSVC; use the C99 one here. */
#if defined(_MSC_VER)
#pragma push_macro("snprintf")
#undef snprintf
#endif

namespace arcl {

/* ------------------------------------------------------------------ JSON */

struct Json {
	enum Type { NUL, BOOL, NUM, STR, ARR, OBJ };
	Type type;
	bool b;
	bool is_int;
	long long i;
	double d;
	std::string s;
	std::vector<Json> arr;
	std::vector<std::pair<std::string, Json> > obj;

	Json() : type(NUL), b(false), is_int(false), i(0), d(0) {}
	static Json null() { return Json(); }
	static Json boolean(bool v) { Json j; j.type = BOOL; j.b = v; return j; }
	static Json integer(long long v) { Json j; j.type = NUM; j.is_int = true; j.i = v; j.d = (double)v; return j; }
	static Json number(double v) { Json j; j.type = NUM; j.d = v; if (v == std::floor(v) && std::fabs(v) < 9.0e15) { j.is_int = true; j.i = (long long)v; } return j; }
	static Json string(const std::string& v) { Json j; j.type = STR; j.s = v; return j; }
	static Json array() { Json j; j.type = ARR; return j; }
	static Json object() { Json j; j.type = OBJ; return j; }

	bool is_null() const { return type == NUL; }
	bool is_object() const { return type == OBJ; }
	const Json* get(const std::string& key) const {
		if (type != OBJ) return NULL;
		for (size_t k = 0; k < obj.size(); ++k) if (obj[k].first == key) return &obj[k].second;
		return NULL;
	}
	bool has(const std::string& key) const { return get(key) != NULL; }
	Json& set(const std::string& key, const Json& value) {
		type = OBJ;
		for (size_t k = 0; k < obj.size(); ++k) if (obj[k].first == key) { obj[k].second = value; return obj[k].second; }
		obj.push_back(std::make_pair(key, value));
		return obj.back().second;
	}
	Json& push(const Json& value) { type = ARR; arr.push_back(value); return arr.back(); }
};

inline Json jint(long long v) { return Json::integer(v); }
inline Json jstr(const std::string& v) { return Json::string(v); }
inline Json jbool(bool v) { return Json::boolean(v); }

namespace detail {
struct Parser {
	const std::string& t;
	size_t p;
	std::string err;
	explicit Parser(const std::string& text) : t(text), p(0) {}
	void ws() { while (p < t.size() && (t[p] == ' ' || t[p] == '\t' || t[p] == '\r' || t[p] == '\n')) ++p; }
	bool fail(const char* m) { if (err.empty()) { char b[96]; snprintf(b, sizeof(b), "%s at byte %u", m, (unsigned)p); err = b; } return false; }
	static void utf8(std::string& out, unsigned long c) {
		if (c < 0x80) out += (char)c;
		else if (c < 0x800) { out += (char)(0xc0 | (c >> 6)); out += (char)(0x80 | (c & 0x3f)); }
		else if (c < 0x10000) { out += (char)(0xe0 | (c >> 12)); out += (char)(0x80 | ((c >> 6) & 0x3f)); out += (char)(0x80 | (c & 0x3f)); }
		else { out += (char)(0xf0 | (c >> 18)); out += (char)(0x80 | ((c >> 12) & 0x3f)); out += (char)(0x80 | ((c >> 6) & 0x3f)); out += (char)(0x80 | (c & 0x3f)); }
	}
	bool hex4(unsigned long* v) {
		if (p + 4 > t.size()) return fail("short \\u escape");
		unsigned long r = 0;
		for (int k = 0; k < 4; ++k) {
			char c = t[p++]; r <<= 4;
			if (c >= '0' && c <= '9') r |= (unsigned long)(c - '0');
			else if (c >= 'a' && c <= 'f') r |= (unsigned long)(c - 'a' + 10);
			else if (c >= 'A' && c <= 'F') r |= (unsigned long)(c - 'A' + 10);
			else return fail("bad \\u escape");
		}
		*v = r; return true;
	}
	bool str(std::string& out) {
		if (p >= t.size() || t[p] != '"') return fail("expected string");
		++p;
		while (p < t.size()) {
			unsigned char c = (unsigned char)t[p++];
			if (c == '"') return true;
			if (c < 0x20) return fail("control character in string");
			if (c != '\\') { out += (char)c; continue; }
			if (p >= t.size()) break;
			char e = t[p++];
			switch (e) {
			case '"': out += '"'; break; case '\\': out += '\\'; break; case '/': out += '/'; break;
			case 'b': out += '\b'; break; case 'f': out += '\f'; break; case 'n': out += '\n'; break;
			case 'r': out += '\r'; break; case 't': out += '\t'; break;
			case 'u': {
				unsigned long c1;
				if (!hex4(&c1)) return false;
				if (c1 >= 0xd800 && c1 < 0xdc00) {
					unsigned long c2;
					if (p + 2 <= t.size() && t[p] == '\\' && t[p + 1] == 'u') { p += 2; if (!hex4(&c2)) return false; }
					else return fail("lone surrogate");
					if (c2 < 0xdc00 || c2 >= 0xe000) return fail("bad surrogate pair");
					c1 = 0x10000 + ((c1 - 0xd800) << 10) + (c2 - 0xdc00);
				}
				else if (c1 >= 0xdc00 && c1 < 0xe000) return fail("lone surrogate");
				utf8(out, c1);
				break;
			}
			default: return fail("bad escape");
			}
		}
		return fail("unterminated string");
	}
	bool num(Json& out) {
		size_t s = p; bool integral = true;
		if (p < t.size() && t[p] == '-') ++p;
		if (p >= t.size() || !(t[p] >= '0' && t[p] <= '9')) return fail("bad number");
		if (t[p] == '0') ++p; else while (p < t.size() && t[p] >= '0' && t[p] <= '9') ++p;
		if (p < t.size() && t[p] == '.') { integral = false; ++p; if (p >= t.size() || !(t[p] >= '0' && t[p] <= '9')) return fail("bad number"); while (p < t.size() && t[p] >= '0' && t[p] <= '9') ++p; }
		if (p < t.size() && (t[p] == 'e' || t[p] == 'E')) { integral = false; ++p; if (p < t.size() && (t[p] == '+' || t[p] == '-')) ++p; if (p >= t.size() || !(t[p] >= '0' && t[p] <= '9')) return fail("bad number"); while (p < t.size() && t[p] >= '0' && t[p] <= '9') ++p; }
		std::string text = t.substr(s, p - s);
		if (integral && text.size() <= 18) { out = Json::integer(strtoll(text.c_str(), NULL, 10)); return true; }
		out = Json::number(strtod(text.c_str(), NULL));
		return true;
	}
	bool value(Json& out, int depth) {
		if (depth > 64) return fail("nesting too deep");
		ws();
		if (p >= t.size()) return fail("unexpected end");
		char c = t[p];
		if (c == '{') {
			++p; out = Json::object(); ws();
			if (p < t.size() && t[p] == '}') { ++p; return true; }
			for (;;) {
				ws(); std::string key; if (!str(key)) return false;
				ws(); if (p >= t.size() || t[p] != ':') return fail("expected ':'");
				++p; Json v; if (!value(v, depth + 1)) return false;
				out.set(key, v);
				ws(); if (p < t.size() && t[p] == ',') { ++p; continue; }
				if (p < t.size() && t[p] == '}') { ++p; return true; }
				return fail("expected ',' or '}'");
			}
		}
		if (c == '[') {
			++p; out = Json::array(); ws();
			if (p < t.size() && t[p] == ']') { ++p; return true; }
			for (;;) {
				Json v; if (!value(v, depth + 1)) return false;
				out.push(v);
				ws(); if (p < t.size() && t[p] == ',') { ++p; continue; }
				if (p < t.size() && t[p] == ']') { ++p; return true; }
				return fail("expected ',' or ']'");
			}
		}
		if (c == '"') { out = Json::string(std::string()); return str(out.s); }
		if (t.compare(p, 4, "true") == 0) { p += 4; out = Json::boolean(true); return true; }
		if (t.compare(p, 5, "false") == 0) { p += 5; out = Json::boolean(false); return true; }
		if (t.compare(p, 4, "null") == 0) { p += 4; out = Json::null(); return true; }
		return num(out);
	}
};
inline void dump_string(const std::string& s, std::string& out) {
	out += '"';
	for (size_t k = 0; k < s.size(); ++k) {
		unsigned char c = (unsigned char)s[k];
		switch (c) {
		case '"': out += "\\\""; break; case '\\': out += "\\\\"; break;
		case '\n': out += "\\n"; break; case '\r': out += "\\r"; break; case '\t': out += "\\t"; break;
		case '\b': out += "\\b"; break; case '\f': out += "\\f"; break;
		default:
			if (c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", c); out += b; }
			else out += (char)c;
		}
	}
	out += '"';
}
inline void dump(const Json& v, std::string& out) {
	switch (v.type) {
	case Json::NUL: out += "null"; break;
	case Json::BOOL: out += v.b ? "true" : "false"; break;
	case Json::NUM: {
		char b[40];
		if (v.is_int) snprintf(b, sizeof(b), "%lld", v.i);
		else if (v.d != v.d || v.d > 1e308 || v.d < -1e308) snprintf(b, sizeof(b), "null");
		else snprintf(b, sizeof(b), "%.10g", v.d);
		out += b; break;
	}
	case Json::STR: dump_string(v.s, out); break;
	case Json::ARR:
		out += '[';
		for (size_t k = 0; k < v.arr.size(); ++k) { if (k) out += ','; dump(v.arr[k], out); }
		out += ']'; break;
	case Json::OBJ:
		out += '{';
		for (size_t k = 0; k < v.obj.size(); ++k) { if (k) out += ','; dump_string(v.obj[k].first, out); out += ':'; dump(v.obj[k].second, out); }
		out += '}'; break;
	}
}
} /* namespace detail */

/* Strict RFC 8259 reader: one value, optional surrounding whitespace. */
inline bool json_parse(const std::string& text, Json* out, std::string* error) {
	detail::Parser ps(text);
	Json v;
	if (!ps.value(v, 0)) { if (error) *error = ps.err; return false; }
	ps.ws();
	if (ps.p != text.size()) { if (error) *error = "trailing data after the JSON value"; return false; }
	*out = v;
	return true;
}
inline std::string json_dump(const Json& v) { std::string out; detail::dump(v, out); return out; }

/* ---------------------------------------------------------------- errors */

/* JSON-RPC protocol error (-32602 for an unknown tool or a wrongly typed
 * argument, 12.1). */
struct RpcError {
	int code;
	std::string message;
	RpcError(int c, const std::string& m) : code(c), message(m) {}
};
/* Tool failure, reported as isError with error.code (12.1). */
struct ToolFailure {
	std::string code;
	std::string message;
	Json extra; /* more payload fields for the error reply (e.g. a macro's results) */
	ToolFailure(const std::string& c, const std::string& m) : code(c), message(m), extra(Json::object()) {}
	ToolFailure(const std::string& c, const std::string& m, const Json& more) : code(c), message(m), extra(more) {}
};
inline RpcError wrong_type(const char* key, const char* want) { return RpcError(-32602, std::string("argument '") + key + "' must be " + want); }
inline ToolFailure bad_argument(const std::string& m) { return ToolFailure("bad_argument", m); }

/* -------------------------------------------------------- numbers, hex */

inline std::string hex(unsigned long long value, int digits) {
	char b[32]; snprintf(b, sizeof(b), "0x%0*llx", digits, value); return b;
}
inline std::string hex_bytes(const unsigned char* data, size_t n) {
	static const char d[] = "0123456789abcdef";
	std::string out; out.reserve(n * 2);
	for (size_t k = 0; k < n; ++k) { out += d[data[k] >> 4]; out += d[data[k] & 15]; }
	return out;
}
inline bool parse_hex_bytes(const std::string& text, std::vector<unsigned char>& out) {
	out.clear();
	if (text.empty() || (text.size() & 1)) return false;
	for (size_t k = 0; k < text.size(); k += 2) {
		int v = 0;
		for (int n = 0; n < 2; ++n) {
			char c = text[k + n]; v <<= 4;
			if (c >= '0' && c <= '9') v |= c - '0';
			else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
			else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
			else return false;
		}
		out.push_back((unsigned char)v);
	}
	return true;
}
/* 12.4: "0x1F", "0X1f", "$1f", "1fh", "1FH"; '#1f' only when allow_hash.
 * A string without a prefix or suffix is rejected (never read as decimal). */
inline bool parse_prefixed_hex(const std::string& text, unsigned long long* value, bool allow_hash) {
	std::string digits;
	if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) digits = text.substr(2);
	else if (text.size() > 1 && text[0] == '$') digits = text.substr(1);
	else if (allow_hash && text.size() > 1 && text[0] == '#') digits = text.substr(1);
	else if (text.size() > 1 && (text[text.size() - 1] == 'h' || text[text.size() - 1] == 'H')) digits = text.substr(0, text.size() - 1);
	else return false;
	if (digits.empty() || digits.size() > 16) return false;
	unsigned long long v = 0;
	for (size_t k = 0; k < digits.size(); ++k) {
		char c = digits[k]; v <<= 4;
		if (c >= '0' && c <= '9') v |= (unsigned long long)(c - '0');
		else if (c >= 'a' && c <= 'f') v |= (unsigned long long)(c - 'a' + 10);
		else if (c >= 'A' && c <= 'F') v |= (unsigned long long)(c - 'A' + 10);
		else return false;
	}
	*value = v;
	return true;
}

/* ------------------------------------------------------------- arguments */

class Args {
public:
	explicit Args(const Json* object) : o(object) {}
	const Json* raw(const char* key) const { return o ? o->get(key) : NULL; }
	bool has(const char* key) const { const Json* v = raw(key); return v && !v->is_null(); }

	/* Integer argument: JSON integer (an integral number such as 5.0 also
	 * counts).  Anything else is a -32602; outside [lo, hi] is bad_argument,
	 * except for more `frames` than a call may run, which is limit_exceeded. */
	bool integer_opt(const char* key, long long lo, long long hi, long long* out) const {
		const Json* v = raw(key);
		if (!v || v->is_null()) return false;
		if (v->type != Json::NUM || !v->is_int) throw wrong_type(key, "an integer");
		if (v->i < lo || v->i > hi) {
			char b[160]; snprintf(b, sizeof(b), "'%s' must be between %lld and %lld (got %lld)", key, lo, hi, v->i);
			if (v->i > hi && !strcmp(key, "frames")) throw ToolFailure("limit_exceeded", b);
			throw bad_argument(b);
		}
		*out = v->i; return true;
	}
	long long integer(const char* key, long long def, long long lo, long long hi) const { long long v = def; integer_opt(key, lo, hi, &v); return v; }
	long long integer_req(const char* key, long long lo, long long hi) const {
		long long v = 0; if (!integer_opt(key, lo, hi, &v)) throw bad_argument(std::string("'") + key + "' is required"); return v;
	}
	bool boolean(const char* key, bool def) const {
		const Json* v = raw(key);
		if (!v || v->is_null()) return def;
		if (v->type != Json::BOOL) throw wrong_type(key, "a boolean");
		return v->b;
	}
	/* Interval argument: a number, or a boolean where true is `on` and false 0. */
	long long interval(const char* key, long long on, long long hi) const {
		const Json* v = raw(key);
		if (v && v->type == Json::BOOL) return v->b ? on : 0;
		if (v && !v->is_null() && (v->type != Json::NUM || !v->is_int)) throw wrong_type(key, "an integer or a boolean");
		return integer(key, 0, 0, hi);
	}
	bool string_opt(const char* key, std::string* out) const {
		const Json* v = raw(key);
		if (!v || v->is_null()) return false;
		if (v->type != Json::STR) throw wrong_type(key, "a string");
		*out = v->s; return true;
	}
	std::string string(const char* key, const std::string& def) const { std::string v = def; string_opt(key, &v); return v; }
	std::string string_req(const char* key) const {
		std::string v; if (!string_opt(key, &v)) throw bad_argument(std::string("'") + key + "' is required"); return v;
	}
	/* Address or register value (12.4): JSON integer >= 0, or a string with
	 * 0x/0X/$ prefix or h/H suffix.  Bare strings are bad_argument. */
	bool address_opt(const char* key, unsigned long long max, unsigned long long* out) const {
		const Json* v = raw(key);
		if (!v || v->is_null()) return false;
		unsigned long long value = 0;
		if (v->type == Json::NUM) {
			if (!v->is_int) throw wrong_type(key, "an integer or a hex string such as \"0x1f\"");
			if (v->i < 0) throw bad_argument(std::string("'") + key + "' must not be negative");
			value = (unsigned long long)v->i;
		}
		else if (v->type == Json::STR) {
			if (!parse_prefixed_hex(v->s, &value, false))
				throw bad_argument(std::string("'") + key + "' string must be hex with a 0x, $ prefix or h suffix (got \"" + v->s + "\"); plain numbers must be JSON integers");
		}
		else throw wrong_type(key, "an integer or a hex string such as \"0x1f\"");
		if (value > max) { throw bad_argument(std::string("'") + key + "' is out of range (max " + hex(max, 1) + ")"); }
		*out = value; return true;
	}
	unsigned long long address_req(const char* key, unsigned long long max) const {
		unsigned long long v = 0; if (!address_opt(key, max, &v)) throw bad_argument(std::string("'") + key + "' is required"); return v;
	}
private:
	const Json* o;
};

/* Slot names (12.9). */
inline bool valid_slot_name(const std::string& name) {
	if (name.empty() || name.size() > 64) return false;
	for (size_t k = 0; k < name.size(); ++k) {
		char c = name[k];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
	}
	return true;
}

/* ------------------------------------------------------- PC-98 key names */

/* 12.6: canonical lower-case names first, then aliases.  Codes are the PC-98
 * keyboard scan codes (NP2 keystat.tbl). */
struct KeyName { const char* name; int code; };
static const KeyName PC98_KEYS[] = {
	{"escape",0x00},{"1",0x01},{"2",0x02},{"3",0x03},{"4",0x04},{"5",0x05},{"6",0x06},{"7",0x07},
	{"8",0x08},{"9",0x09},{"0",0x0a},{"minus",0x0b},{"caret",0x0c},{"backslash",0x0d},{"backspace",0x0e},{"tab",0x0f},
	{"q",0x10},{"w",0x11},{"e",0x12},{"r",0x13},{"t",0x14},{"y",0x15},{"u",0x16},{"i",0x17},
	{"o",0x18},{"p",0x19},{"at",0x1a},{"leftbracket",0x1b},{"return",0x1c},{"a",0x1d},{"s",0x1e},{"d",0x1f},
	{"f",0x20},{"g",0x21},{"h",0x22},{"j",0x23},{"k",0x24},{"l",0x25},{"semicolon",0x26},{"colon",0x27},
	{"rightbracket",0x28},{"z",0x29},{"x",0x2a},{"c",0x2b},{"v",0x2c},{"b",0x2d},{"n",0x2e},{"m",0x2f},
	{"comma",0x30},{"period",0x31},{"slash",0x32},{"underscore",0x33},{"space",0x34},{"xfer",0x35},{"rollup",0x36},{"rolldown",0x37},
	{"insert",0x38},{"delete",0x39},{"up",0x3a},{"left",0x3b},{"right",0x3c},{"down",0x3d},{"home",0x3e},{"help",0x3f},
	{"kp_minus",0x40},{"kp_divide",0x41},{"kp7",0x42},{"kp8",0x43},{"kp9",0x44},{"kp_multiply",0x45},{"kp4",0x46},{"kp5",0x47},
	{"kp6",0x48},{"kp_plus",0x49},{"kp1",0x4a},{"kp2",0x4b},{"kp3",0x4c},{"kp_equal",0x4d},{"kp0",0x4e},{"kp_comma",0x4f},
	{"kp_period",0x50},{"nfer",0x51},{"vf1",0x52},{"vf2",0x53},{"vf3",0x54},{"vf4",0x55},{"vf5",0x56},
	{"stop",0x60},{"copy",0x61},{"f1",0x62},{"f2",0x63},{"f3",0x64},{"f4",0x65},{"f5",0x66},{"f6",0x67},
	{"f7",0x68},{"f8",0x69},{"f9",0x6a},{"f10",0x6b},
	{"shift",0x70},{"caps",0x71},{"kana",0x72},{"grph",0x73},{"ctrl",0x74},
	{"lwin",0x77},{"rwin",0x78},{"app",0x79},{"rshift",0x7d},
	/* aliases (12.6 common aliases, then PC-98 / NP2 spellings) */
	{"enter",0x1c},{"ret",0x1c},{"esc",0x00},{"bs",0x0e},{"ins",0x38},{"del",0x39},{"spc",0x34},
	{"equal",0x4d},{"equals",0x4d},{"yen",0x0d},{"ro",0x33},
	{"clr",0x3e},{"home_clr",0x3e},{"hmcr",0x3e},{"end",0x3f},
	{"roll_up",0x36},{"roll_down",0x37},{"rlup",0x36},{"rldn",0x37},
	{"pagedown",0x36},{"pageup",0x37},
	{"f11",0x52},{"f12",0x53},{"f13",0x54},{"f14",0x55},{"f15",0x56},
	{"graph",0x73},{"alt",0x73},{"capslock",0x71},{"control",0x74},{"lshift",0x70},
	{"kp_slash",0x41},{"kp_asterisk",0x45},{"kp_star",0x45},{"kp_dot",0x50},
};
static const size_t PC98_KEY_COUNT = sizeof(PC98_KEYS) / sizeof(PC98_KEYS[0]);

inline std::string lower_ascii(const std::string& s) {
	std::string out(s);
	for (size_t k = 0; k < out.size(); ++k) if (out[k] >= 'A' && out[k] <= 'Z') out[k] = (char)(out[k] - 'A' + 'a');
	return out;
}
/* -1 when unknown. */
inline int key_code(const std::string& name) {
	std::string n = lower_ascii(name);
	for (size_t k = 0; k < PC98_KEY_COUNT; ++k) if (n == PC98_KEYS[k].name) return PC98_KEYS[k].code;
	return -1;
}
/* Canonical name of a scan code, or "" when the code has no name. */
inline std::string key_name(int code) {
	for (size_t k = 0; k < PC98_KEY_COUNT; ++k) if (PC98_KEYS[k].code == code) return PC98_KEYS[k].name;
	return std::string();
}

/* Joypad (one port, NP2's ARCL virtual joystick).  Bit values as read by
 * keystat_getjoy(): up=1 down=2 left=4 right=8 trigger1=16 trigger2=32. */
struct PadButton { const char* name; int bit; };
static const PadButton PC98_PAD[] = {
	{"up",1},{"down",2},{"left",4},{"right",8},{"a",16},{"b",32},
	{"trigger1",16},{"trigger2",32},{"button1",16},{"button2",32},{"1",16},{"2",32},
};
inline int pad_bit(const std::string& name) {
	std::string n = lower_ascii(name);
	for (size_t k = 0; k < sizeof(PC98_PAD) / sizeof(PC98_PAD[0]); ++k) if (n == PC98_PAD[k].name) return PC98_PAD[k].bit;
	return -1;
}
inline Json pad_names(int held) {
	Json out = Json::array();
	for (size_t k = 0; k < 6; ++k) if (held & PC98_PAD[k].bit) out.push(jstr(PC98_PAD[k].name));
	return out;
}

/* ---------------------------------------------------------------- layers */

enum { LAYER_BIT_L0 = 1, LAYER_BIT_L1 = 2, LAYER_BIT_L2 = 4, LAYER_BIT_L3 = 8, LAYER_BIT_L4 = 16, LAYER_BITS_ALL = 31 };

/* --mcp-layers value: the comma list used by the other ARCL servers
 * ("control,l0,l1", "all"; control is always on and may be omitted), or the
 * older single number N meaning L0..LN (kept as an alias).  Returns the layer
 * bit mask, or -1 for an unknown or repeated word. */
inline int parse_layers(const char* text) {
	if (!text) return -1;
	std::string s(text);
	if (!s.empty() && s[0] >= '0' && s[0] <= '9') {
		if (s.size() != 1 || s[0] > '4') return -1;
		return (1 << (s[0] - '0' + 1)) - 1;
	}
	int mask = 0; bool seen_control = false; size_t start = 0;
	if (s.empty()) return -1;
	for (;;) {
		size_t comma = s.find(',', start);
		std::string word = lower_ascii(s.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
		while (!word.empty() && word[0] == ' ') word.erase(0, 1);
		while (!word.empty() && word[word.size() - 1] == ' ') word.erase(word.size() - 1);
		int bit = 0;
		if (word == "control") { if (seen_control) return -1; seen_control = true; }
		else if (word == "all") { if (mask) return -1; mask = LAYER_BITS_ALL; }
		else if (word.size() == 2 && word[0] == 'l' && word[1] >= '0' && word[1] <= '4') bit = 1 << (word[1] - '0');
		else return -1;
		if (bit) { if (mask & bit) return -1; mask |= bit; }
		if (comma == std::string::npos) break;
		start = comma + 1;
	}
	return mask;
}
inline Json layer_names(int mask) {
	Json out = Json::array(); out.push(jstr("control"));
	for (int k = 0; k <= 4; ++k) if (mask & (1 << k)) { char b[4]; snprintf(b, sizeof(b), "l%d", k); out.push(jstr(b)); }
	return out;
}

/* ----------------------------------------------------- base64, PNG, CRC */

inline std::string base64(const unsigned char* data, size_t n) {
	static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string out; out.reserve(((n + 2) / 3) * 4);
	for (size_t k = 0; k < n; k += 3) {
		unsigned v = (unsigned)data[k] << 16;
		if (k + 1 < n) v |= (unsigned)data[k + 1] << 8;
		if (k + 2 < n) v |= data[k + 2];
		out += table[(v >> 18) & 63]; out += table[(v >> 12) & 63];
		out += k + 1 < n ? table[(v >> 6) & 63] : '=';
		out += k + 2 < n ? table[v & 63] : '=';
	}
	return out;
}
inline unsigned long crc32_update(unsigned long crc, const unsigned char* data, size_t n) {
	static unsigned long table[256]; static bool ready = false;
	if (!ready) {
		for (unsigned long k = 0; k < 256; ++k) { unsigned long c = k; for (int b = 0; b < 8; ++b) c = (c & 1) ? 0xedb88320UL ^ (c >> 1) : c >> 1; table[k] = c; }
		ready = true;
	}
	crc ^= 0xffffffffUL;
	for (size_t k = 0; k < n; ++k) crc = table[(crc ^ data[k]) & 0xff] ^ (crc >> 8);
	return crc ^ 0xffffffffUL;
}
namespace detail {
inline void put_be32(std::vector<unsigned char>& out, unsigned long v) {
	out.push_back((unsigned char)(v >> 24)); out.push_back((unsigned char)(v >> 16)); out.push_back((unsigned char)(v >> 8)); out.push_back((unsigned char)v);
}
inline void png_chunk(std::vector<unsigned char>& out, const char* type, const std::vector<unsigned char>& data) {
	put_be32(out, (unsigned long)data.size());
	size_t at = out.size();
	out.insert(out.end(), type, type + 4);
	out.insert(out.end(), data.begin(), data.end());
	put_be32(out, crc32_update(0, &out[at], out.size() - at));
}
}
/* 8-bit RGB PNG with an uncompressed ("stored") zlib stream: no zlib needed. */
inline std::vector<unsigned char> png_encode_rgb(const unsigned char* rgb, int width, int height) {
	std::vector<unsigned char> raw;
	raw.reserve((size_t)height * ((size_t)width * 3 + 1));
	for (int y = 0; y < height; ++y) { raw.push_back(0); raw.insert(raw.end(), rgb + (size_t)y * width * 3, rgb + (size_t)(y + 1) * width * 3); }
	std::vector<unsigned char> z;
	z.push_back(0x78); z.push_back(0x01);
	size_t pos = 0;
	do {
		size_t len = raw.size() - pos; if (len > 65535) len = 65535;
		z.push_back(pos + len >= raw.size() ? 1 : 0);
		z.push_back((unsigned char)len); z.push_back((unsigned char)(len >> 8));
		z.push_back((unsigned char)~len); z.push_back((unsigned char)(~len >> 8));
		z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + len);
		pos += len;
	} while (pos < raw.size());
	unsigned long a = 1, b = 0;
	for (size_t k = 0; k < raw.size(); ++k) { a = (a + raw[k]) % 65521UL; b = (b + a) % 65521UL; }
	detail::put_be32(z, (b << 16) | a);
	std::vector<unsigned char> png;
	static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
	png.insert(png.end(), sig, sig + 8);
	std::vector<unsigned char> ihdr;
	detail::put_be32(ihdr, (unsigned long)width); detail::put_be32(ihdr, (unsigned long)height);
	ihdr.push_back(8); ihdr.push_back(2); ihdr.push_back(0); ihdr.push_back(0); ihdr.push_back(0);
	detail::png_chunk(png, "IHDR", ihdr);
	detail::png_chunk(png, "IDAT", z);
	detail::png_chunk(png, "IEND", std::vector<unsigned char>());
	return png;
}

/* ------------------------------------------------------ JSON-RPC server */

struct Image { std::string mime; std::string data_base64; };
struct ToolResult {
	Json payload;
	std::vector<Image> images;
	ToolResult() : payload(Json::object()) {}
};

/* What the dispatcher needs from the emulator side. */
class Backend {
public:
	virtual ~Backend() {}
	virtual Json tools_list() = 0;                              /* array of the exposed tools */
	virtual bool tool_exposed(const std::string& name) = 0;     /* false: unknown or layer off */
	virtual void add_common_fields(Json& payload) = 0;          /* machine, frame, state, running */
	virtual ToolResult call_tool(const std::string& name, const Args& args) = 0; /* may throw RpcError / ToolFailure */
	virtual std::string instructions() = 0;
	virtual std::string server_name() = 0;
	virtual std::string server_version() = 0;
};

static const char* const SUPPORTED_PROTOCOLS[] = {"2025-06-18", "2025-03-26", "2024-11-05"};

inline std::string rpc_error_line(const std::string& id, int code, const std::string& message) {
	Json e = Json::object(); e.set("code", jint(code)); e.set("message", jstr(message));
	std::string out = "{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"error\":";
	detail::dump(e, out);
	return out + "}";
}
inline std::string rpc_result_line(const std::string& id, const Json& result) {
	std::string out = "{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":";
	detail::dump(result, out);
	return out + "}";
}
/* Build the tools/call result of 12.1: image blocks, one text block holding
 * the payload JSON, the same payload as structuredContent. */
inline Json tool_envelope(const Json& payload, const std::vector<Image>& images, bool is_error) {
	Json result = Json::object();
	Json& content = result.set("content", Json::array());
	for (size_t k = 0; k < images.size(); ++k) {
		Json block = Json::object();
		block.set("type", jstr("image")); block.set("data", jstr(images[k].data_base64)); block.set("mimeType", jstr(images[k].mime));
		content.push(block);
	}
	Json text = Json::object(); text.set("type", jstr("text")); text.set("text", jstr(json_dump(payload)));
	content.push(text);
	result.set("structuredContent", payload);
	if (is_error) result.set("isError", jbool(true));
	return result;
}
inline Json error_payload(Backend& backend, const std::string& code, const std::string& message, const Json* extra = NULL) {
	Json payload = Json::object();
	Json err = Json::object(); err.set("code", jstr(code)); err.set("message", jstr(message));
	payload.set("error", err);
	if (extra && extra->is_object()) {
		for (size_t k = 0; k < extra->obj.size(); ++k) { if (extra->obj[k].first != "error") payload.set(extra->obj[k].first, extra->obj[k].second); }
	}
	backend.add_common_fields(payload);
	return payload;
}

/* Handle one input line.  Returns the reply line, or "" when no reply is due
 * (notification, blank line). */
inline std::string handle_line(const std::string& line, Backend& backend) {
	size_t first = line.find_first_not_of(" \t\r\n");
	if (first == std::string::npos) return std::string();
	Json request; std::string perr;
	if (!json_parse(line, &request, &perr)) return rpc_error_line("null", -32700, "Parse error: " + perr);
	if (!request.is_object()) return rpc_error_line("null", -32600, "Invalid Request: expected a JSON-RPC object (batches are not supported)");
	const Json* idv = request.get("id");
	std::string id = "null";
	if (idv) {
		if (idv->type != Json::NUM && idv->type != Json::STR && idv->type != Json::NUL) return rpc_error_line("null", -32600, "Invalid Request: id must be a string or a number");
		id = json_dump(*idv);
	}
	const Json* method = request.get("method");
	if (!method || method->type != Json::STR) {
		if (!idv) return std::string(); /* a response or junk without id: nothing to answer */
		return rpc_error_line(id, -32600, "Invalid Request: method must be a string");
	}
	const Json* jv = request.get("jsonrpc");
	if (jv && !(jv->type == Json::STR && jv->s == "2.0") && idv) return rpc_error_line(id, -32600, "Invalid Request: jsonrpc must be \"2.0\"");
	if (!idv) return std::string(); /* notification (notifications/initialized, cancelled, ...): never answered */
	const std::string& m = method->s;
	const Json* params = request.get("params");
	if (params && !params->is_null() && params->type != Json::OBJ && params->type != Json::ARR) return rpc_error_line(id, -32600, "Invalid Request: params must be an object");
	if (m == "initialize") {
		std::string version = SUPPORTED_PROTOCOLS[0];
		const Json* pv = params ? params->get("protocolVersion") : NULL;
		if (pv && pv->type == Json::STR) {
			for (size_t k = 0; k < sizeof(SUPPORTED_PROTOCOLS) / sizeof(SUPPORTED_PROTOCOLS[0]); ++k) { if (pv->s == SUPPORTED_PROTOCOLS[k]) version = pv->s; }
		}
		Json r = Json::object();
		r.set("protocolVersion", jstr(version));
		Json caps = Json::object(); Json tools = Json::object(); tools.set("listChanged", jbool(false)); caps.set("tools", tools);
		r.set("capabilities", caps);
		Json info = Json::object(); info.set("name", jstr(backend.server_name())); info.set("version", jstr(backend.server_version()));
		r.set("serverInfo", info);
		r.set("instructions", jstr(backend.instructions()));
		return rpc_result_line(id, r);
	}
	if (m == "ping") return rpc_result_line(id, Json::object());
	if (m == "tools/list") { Json r = Json::object(); r.set("tools", backend.tools_list()); return rpc_result_line(id, r); }
	if (m == "tools/call") {
		if (!params || params->type != Json::OBJ) return rpc_error_line(id, -32602, "Invalid params: params must be an object with name and arguments");
		const Json* name = params->get("name");
		if (!name || name->type != Json::STR) return rpc_error_line(id, -32602, "Invalid params: params.name must be a string");
		const Json* arguments = params->get("arguments");
		Json empty = Json::object();
		if (arguments && arguments->is_null()) arguments = NULL;
		if (arguments && arguments->type != Json::OBJ) return rpc_error_line(id, -32602, "Invalid params: params.arguments must be an object");
		if (!backend.tool_exposed(name->s)) return rpc_error_line(id, -32602, "Unknown tool (or its layer is not enabled by --mcp-layers): " + name->s);
		Args args(arguments ? arguments : &empty);
		try {
			ToolResult r = backend.call_tool(name->s, args);
			backend.add_common_fields(r.payload);
			return rpc_result_line(id, tool_envelope(r.payload, r.images, false));
		}
		catch (const RpcError& e) { return rpc_error_line(id, e.code, e.message); }
		catch (const ToolFailure& f) { return rpc_result_line(id, tool_envelope(error_payload(backend, f.code, f.message, &f.extra), std::vector<Image>(), true)); }
		catch (const std::exception& x) { return rpc_result_line(id, tool_envelope(error_payload(backend, "internal", x.what()), std::vector<Image>(), true)); }
	}
	return rpc_error_line(id, -32601, "Method not found: " + m);
}

} /* namespace arcl */

#if defined(_MSC_VER)
#pragma pop_macro("snprintf")
#endif
