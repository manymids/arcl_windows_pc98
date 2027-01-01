/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2026, manymids */
/*
 * Minimal ATL compatibility layer for builds that do not have the optional
 * Visual C++ ATL/MFC workload installed.  NP21/W only needs CRegKey and the
 * Unicode conversion macros below; it does not use ATL objects or COM smart
 * pointers.  Keeping this local also makes the project buildable with the
 * standard Desktop C++ workload.
 */
#pragma once

#include <windows.h>
#include <tchar.h>

#ifndef USES_CONVERSION
#define USES_CONVERSION
#endif

#if defined(_UNICODE)
#define T2W(value) (const wchar_t *)(value)
#define W2CT(value) (const TCHAR *)(value)
#else
inline const wchar_t* np21_atl_a2w(const char* value) {
	static thread_local wchar_t buffer[1024];
	if (!value) return NULL;
	MultiByteToWideChar(CP_ACP, 0, value, -1, buffer, _countof(buffer));
	return buffer;
}
inline const char* np21_atl_w2a(const wchar_t* value) {
	static thread_local char buffer[2048];
	if (!value) return NULL;
	WideCharToMultiByte(CP_ACP, 0, value, -1, buffer, _countof(buffer), NULL, NULL);
	return buffer;
}
#define T2W(value) np21_atl_a2w(value)
#define W2CT(value) np21_atl_w2a(value)
#endif

class CRegKey {
public:
	CRegKey() : key_(NULL) {}
	~CRegKey() { Close(); }
	operator HKEY() const { return key_; }

	LONG Open(HKEY parent, LPCTSTR subkey, REGSAM access = KEY_READ) {
		Close();
		return RegOpenKeyEx(parent, subkey, 0, access, &key_);
	}
	LONG QueryValue(LPTSTR value, LPCTSTR name, ULONG* chars) const {
		DWORD type = 0;
		DWORD bytes = chars ? *chars * sizeof(TCHAR) : 0;
		LONG result = RegQueryValueEx(key_, name, NULL, &type, reinterpret_cast<LPBYTE>(value), chars ? &bytes : NULL);
		if (chars) *chars = bytes / sizeof(TCHAR);
		return result;
	}
	void Close() {
		if (key_) { RegCloseKey(key_); key_ = NULL; }
	}

private:
	HKEY key_;
	CRegKey(const CRegKey&);
	CRegKey& operator=(const CRegKey&);
};
