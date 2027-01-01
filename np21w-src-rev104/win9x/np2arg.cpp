/**
 *	@file	np2arg.cpp
 *	@brief	引数情報クラスの動作の定義を行います
 */

#include "compiler.h"
#include "np2arg.h"
#include "dosio.h"
#include "arcl_mcp.h"

#define	MAXARG		32				//!< 最大引数エントリ数
#define	ARG_BASE	1				//!< win32 の lpszCmdLine の場合の開始エントリ

//! 唯一のインスタンスです
Np2Arg Np2Arg::sm_instance;

/**
 * コンストラクタ
 */
Np2Arg::Np2Arg()
{
	ZeroMemory(this, sizeof(*this));
	m_mcpLayers = 31;	// ARCL: layer bit mask, all of l0..l4
}

/**
 * デストラクタ
 */
Np2Arg::~Np2Arg()
{
	if(m_lpArg){
		free(m_lpArg);
		m_lpArg = NULL;
	}
	if(m_lpIniFile){
		free(m_lpIniFile); // np21w ver0.86 rev8
		m_lpIniFile = NULL;
	}
}

// ARCL: --mcp-layers value (ASCII) -> layer bit mask, -1 when it cannot be read
static int arcl_layers_from(LPCTSTR value)
{
	char text[64];
	int n = 0;
	for (; value[n] && n < 63; n++) text[n] = (value[n] > 0 && value[n] < 0x80) ? (char)value[n] : '?';
	text[n] = '\0';
	return value[n] ? -1 : arcl_mcp_parse_layers(text);
}

/**
 * パース
 */
void Np2Arg::Parse()
{
	LPCTSTR lpIniFile = NULL;

	// 引数読み出し
	if(m_lpArg) {
		free(m_lpArg);
	}
	m_lpArg = _tcsdup(::GetCommandLine());

	LPTSTR argv[MAXARG];
	const int argc = ::milstr_getarg(m_lpArg, argv, _countof(argv));

	int nDrive = 0;
	int nCDrive = 0;

	for (int i = ARG_BASE; i < argc; i++)
	{
		LPCTSTR lpArg = argv[i];
		if ((lpArg[0] == TEXT('/')) || (lpArg[0] == TEXT('-')))
		{
			if (_tcsicmp(lpArg, TEXT("--mcp")) == 0) {
				m_fMcp = true;
				continue;
			}
			if (_tcsnicmp(lpArg, TEXT("--mcp-layers"), 12) == 0) {
				LPCTSTR value = lpArg + 12;
				m_fMcp = true;
				if (*value == TEXT('=')) ++value;
				// ARCL: "control,l0,l1" / "all" (also as the next argument), or the old single number 0-4;
				// an unreadable value is reported by arcl_mcp_start() and ends the program
				if (*value == TEXT('\0') && i + 1 < argc && arcl_layers_from(argv[i + 1]) >= 0) value = argv[++i];
				if (*value) m_mcpLayers = arcl_layers_from(value);
				continue;
			}
			switch (_totlower(lpArg[1]))
			{
				case 'f':
					m_fFullscreen = true;
					break;

				case 'i':
					lpIniFile = &lpArg[2];
					break;
			}
		}
		else
		{
			LPCTSTR lpExt = ::file_getext(lpArg);
			if (::file_cmpname(lpExt, TEXT("ini")) == 0 || ::file_cmpname(lpExt, TEXT("npc")) == 0 || ::file_cmpname(lpExt, TEXT("npcfg")) == 0 || ::file_cmpname(lpExt, TEXT("np2cfg")) == 0 || ::file_cmpname(lpExt, TEXT("np21cfg")) == 0 || ::file_cmpname(lpExt, TEXT("np21wcfg")) == 0)
			{
				lpIniFile = lpArg;
			}
			else if (::file_cmpname(lpExt, TEXT("iso")) == 0 || ::file_cmpname(lpExt, TEXT("cue")) == 0 || ::file_cmpname(lpExt, TEXT("ccd")) == 0 || ::file_cmpname(lpExt, TEXT("cdm")) == 0 || ::file_cmpname(lpExt, TEXT("mds")) == 0 || ::file_cmpname(lpExt, TEXT("nrg")) == 0)
			{
				// CDぽい
				if (nCDrive < _countof(m_lpCDisk))
				{
					m_lpCDisk[nCDrive++] = lpArg;
				}
			}
			else 
			{
				// ディスク扱い
				if (nDrive < _countof(m_lpDisk))
				{
					m_lpDisk[nDrive++] = lpArg;
				}
			}
		}
	}
	if(lpIniFile){ // np21w ver0.86 rev8
		LPTSTR strbuf;
		strbuf = (LPTSTR)calloc(500, sizeof(TCHAR));
		if(!(_tcsstr(lpIniFile,_T(":"))!=NULL || (lpIniFile[0]=='\\'))){
			// ファイル名のみの指定っぽかったら現在のディレクトリを結合
			//getcwd(pathname, 300);
			GetCurrentDirectory(500, strbuf);
			if(strbuf[_tcslen(strbuf)-1]!='\\'){
				_tcscat(strbuf, _T("\\")); // XXX: Linuxとかだったらスラッシュじゃないと駄目だよね？ -> Win専用だから問題ない
			}
		}
		_tcscat(strbuf, lpIniFile);
		m_lpIniFile = strbuf;
	}
}

/**
 * ディスク情報をクリア
 */
void Np2Arg::ClearDisk()
{
	ZeroMemory(m_lpDisk, sizeof(m_lpDisk));
	ZeroMemory(m_lpCDisk, sizeof(m_lpCDisk));
}
