/* SPDX-License-Identifier: GPL-2.0 */
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "flasher_core.h"

#define IDC_EDIT_IP      101
#define IDC_EDIT_PORT    102
#define IDC_EDIT_USER    103
#define IDC_EDIT_PASS    104
#define IDC_BTN_CHECK    105
#define IDC_BTN_INSTALL  106
#define IDC_BTN_BOOTWEB  107
#define IDC_PROGRESS     108
#define IDC_STATIC_STAGE 109
#define IDC_EDIT_LOG     110

#define WM_APP_LOG       (WM_APP + 1)
#define WM_APP_PROGRESS  (WM_APP + 2)
#define WM_APP_DONE      (WM_APP + 3)

enum worker_action {
	ACT_CHECK = 1,
	ACT_INSTALL = 2,
	ACT_BOOTWEB = 3,
};

struct worker_arg {
	HWND hwnd;
	enum worker_action action;
	struct flasher_config cfg;
};

struct prog_payload {
	int pct;
	wchar_t *stage;
};

static HWND g_hwnd;
static HWND g_hIp, g_hPort, g_hUser, g_hPass;
static HWND g_hCheck, g_hInstall, g_hBootweb;
static HWND g_hProg, g_hStage, g_hLog;
static HFONT g_hFont;
static volatile int g_busy = 0;

static wchar_t *utf8_to_wide(const char *s)
{
	int len;
	wchar_t *w;
	if (!s)
		return _wcsdup(L"");
	len = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
	if (len <= 0)
		return _wcsdup(L"");
	w = (wchar_t *)malloc((size_t)len * sizeof(wchar_t));
	if (!w)
		return NULL;
	MultiByteToWideChar(CP_UTF8, 0, s, -1, w, len);
	return w;
}

static void wide_to_utf8(const wchar_t *w, char *out, size_t cap)
{
	if (!w || !out || cap == 0)
		return;
	WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL);
	out[cap - 1] = '\0';
}

static void append_log_w(const wchar_t *text)
{
	int len = GetWindowTextLengthW(g_hLog);
	SendMessageW(g_hLog, EM_SETSEL, (WPARAM)len, (LPARAM)len);
	SendMessageW(g_hLog, EM_REPLACESEL, FALSE, (LPARAM)text);
	SendMessageW(g_hLog, EM_REPLACESEL, FALSE, (LPARAM)L"\r\n");
}

static void cb_log(void *ctx, const char *utf8_line)
{
	HWND hwnd = (HWND)ctx;
	wchar_t *w = utf8_to_wide(utf8_line);
	if (w)
		PostMessageW(hwnd, WM_APP_LOG, 0, (LPARAM)w);
}

static void cb_prog(void *ctx, int pct, const char *utf8_stage)
{
	HWND hwnd = (HWND)ctx;
	struct prog_payload *p = (struct prog_payload *)malloc(sizeof(*p));
	if (!p)
		return;
	p->pct = pct;
	p->stage = utf8_to_wide(utf8_stage);
	PostMessageW(hwnd, WM_APP_PROGRESS, 0, (LPARAM)p);
}

static DWORD WINAPI worker_thread(LPVOID lp)
{
	struct worker_arg *arg = (struct worker_arg *)lp;
	struct flasher_callbacks cb;
	int rc = -1;
	int state = FLASHER_STATE_OEM;

	cb.ctx = arg->hwnd;
	cb.log = cb_log;
	cb.progress = cb_prog;

	if (arg->action == ACT_CHECK) {
		rc = flasher_check_status(&arg->cfg, &cb, &state);
	} else if (arg->action == ACT_INSTALL) {
		rc = flasher_install_bootweb(&arg->cfg, &cb);
	} else if (arg->action == ACT_BOOTWEB) {
		rc = flasher_enter_bootweb(&arg->cfg, &cb);
	}

	PostMessageW(arg->hwnd, WM_APP_DONE, (WPARAM)arg->action, (LPARAM)(rc == 0 ? 1 : 0));
	free(arg);
	return 0;
}

static void set_busy(int busy)
{
	g_busy = busy;
	EnableWindow(g_hCheck, !busy);
	EnableWindow(g_hInstall, !busy);
	EnableWindow(g_hBootweb, !busy);
}

static void read_config_from_ui(struct flasher_config *cfg)
{
	wchar_t wbuf[256];

	memset(cfg, 0, sizeof(*cfg));
	GetWindowTextW(g_hIp, wbuf, 64);
	wide_to_utf8(wbuf, cfg->host, sizeof(cfg->host));

	GetWindowTextW(g_hPort, wbuf, 16);
	cfg->port = _wtoi(wbuf);
	if (cfg->port <= 0)
		cfg->port = 23;

	GetWindowTextW(g_hUser, wbuf, 64);
	wide_to_utf8(wbuf, cfg->user, sizeof(cfg->user));

	GetWindowTextW(g_hPass, wbuf, 64);
	wide_to_utf8(wbuf, cfg->pass, sizeof(cfg->pass));
}

static void start_action(enum worker_action act)
{
	struct worker_arg *arg;
	HANDLE hThread;

	if (g_busy)
		return;

	arg = (struct worker_arg *)calloc(1, sizeof(*arg));
	if (!arg)
		return;
	arg->hwnd = g_hwnd;
	arg->action = act;
	read_config_from_ui(&arg->cfg);

	if (act == ACT_INSTALL) {
		if (MessageBoxW(
			g_hwnd,
			L"确认将网页版 U-Boot (ZTE-BootWeb) 刷入当前光猫吗？\n\n"
			L"• 仅写入空闲分区 mtd6 并配置 U-Boot 引导项，原厂分区与 U-Boot 代码主体保持不动。\n"
			L"• 本工具不直接刷写系统固件；刷入完成后约 20~25 秒自动进入 BootWeb 网页台。\n"
			L"• 届时可在浏览器中自行选择 OpenWrt 固件上传刷入，刷写期间切勿断电。",
			L"确认刷入网页版 U-Boot (BootWeb)",
			MB_YESNO | MB_ICONQUESTION) != IDYES) {
			free(arg);
			return;
		}
	}

	set_busy(1);
	SendMessageW(g_hProg, PBM_SETPOS, 0, 0);
	hThread = CreateThread(NULL, 0, worker_thread, arg, 0, NULL);
	if (hThread) {
		CloseHandle(hThread);
	} else {
		set_busy(0);
		free(arg);
	}
}

static HWND mk_ctrl(const wchar_t *cls, const wchar_t *txt, DWORD style,
		    int x, int y, int w, int h, int id)
{
	HWND hw = CreateWindowExW(0, cls, txt, WS_CHILD | WS_VISIBLE | style,
				  x, y, w, h, g_hwnd, (HMENU)(INT_PTR)id,
				  GetModuleHandleW(NULL), NULL);
	SendMessageW(hw, WM_SETFONT, (WPARAM)g_hFont, TRUE);
	return hw;
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_CREATE:
		g_hwnd = hwnd;
		g_hFont = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
				      DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
				      CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");

		mk_ctrl(L"STATIC", L"光猫 IP：", 0, 18, 20, 70, 22, 0);
		g_hIp = mk_ctrl(L"EDIT", L"192.168.1.1", WS_BORDER | ES_AUTOHSCROLL, 90, 17, 130, 24, IDC_EDIT_IP);

		mk_ctrl(L"STATIC", L"Telnet 端口：", 0, 235, 20, 88, 22, 0);
		g_hPort = mk_ctrl(L"EDIT", L"23", WS_BORDER | ES_NUMBER, 325, 17, 60, 24, IDC_EDIT_PORT);

		mk_ctrl(L"STATIC", L"用户名：", 0, 405, 20, 58, 22, 0);
		g_hUser = mk_ctrl(L"EDIT", L"root", WS_BORDER | ES_AUTOHSCROLL, 465, 17, 80, 24, IDC_EDIT_USER);

		mk_ctrl(L"STATIC", L"密码：", 0, 560, 20, 46, 22, 0);
		g_hPass = mk_ctrl(L"EDIT", L"Zte521", WS_BORDER | ES_AUTOHSCROLL, 608, 17, 92, 24, IDC_EDIT_PASS);

		g_hCheck = mk_ctrl(L"BUTTON", L"检测设备状态", BS_PUSHBUTTON, 18, 56, 170, 34, IDC_BTN_CHECK);
		g_hInstall = mk_ctrl(L"BUTTON", L"一键刷入 BootWeb 引导", BS_DEFPUSHBUTTON, 206, 56, 280, 34, IDC_BTN_INSTALL);
		g_hBootweb = mk_ctrl(L"BUTTON", L"原厂重启进 BootWeb", BS_PUSHBUTTON, 504, 56, 196, 34, IDC_BTN_BOOTWEB);

		g_hStage = mk_ctrl(L"STATIC", L"就绪：请先用网线直连已开启 Telnet 的中兴光猫。", 0, 18, 102, 682, 20, IDC_STATIC_STAGE);
		g_hProg = CreateWindowExW(0, PROGRESS_CLASSW, NULL, WS_CHILD | WS_VISIBLE | PBS_SMOOTH,
					  18, 126, 682, 20, hwnd, (HMENU)IDC_PROGRESS,
					  GetModuleHandleW(NULL), NULL);
		SendMessageW(g_hProg, PBM_SETRANGE, 0, MAKELPARAM(0, 100));

		g_hLog = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
					 WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
					 18, 158, 682, 264, hwnd, (HMENU)IDC_EDIT_LOG,
					 GetModuleHandleW(NULL), NULL);
		SendMessageW(g_hLog, WM_SETFONT, (WPARAM)g_hFont, TRUE);

		append_log_w(L"欢迎使用 （A梦） ZTE-BootWeb 一键刷机工具");
		append_log_w(L"说明：本工具仅免拆刷入网页版 U-Boot (BootWeb)，刷完自动打开恢复页面，请在该页面自行上传 OpenWrt 固件。");
		append_log_w(L"支持型号如下：（更多机型添加中）");
		append_log_w(L"ZX279131 : F7610 / F7610U / F4610U / F7610M0");
		append_log_w(L"ZX279132 :");
		append_log_w(L"ZX279133 :");
		return 0;

	case WM_COMMAND:
		switch (LOWORD(wp)) {
		case IDC_BTN_CHECK:
			start_action(ACT_CHECK);
			return 0;
		case IDC_BTN_INSTALL:
			start_action(ACT_INSTALL);
			return 0;
		case IDC_BTN_BOOTWEB:
			start_action(ACT_BOOTWEB);
			return 0;
		}
		break;

	case WM_APP_LOG: {
		wchar_t *w = (wchar_t *)lp;
		if (w) {
			append_log_w(w);
			free(w);
		}
		return 0;
	}

	case WM_APP_PROGRESS: {
		struct prog_payload *p = (struct prog_payload *)lp;
		if (p) {
			SendMessageW(g_hProg, PBM_SETPOS, (WPARAM)p->pct, 0);
			if (p->stage && p->stage[0])
				SetWindowTextW(g_hStage, p->stage);
			free(p->stage);
			free(p);
		}
		return 0;
	}

	case WM_APP_DONE: {
		enum worker_action act = (enum worker_action)wp;
		int ok = (int)lp;
		set_busy(0);
		if (ok && (act == ACT_INSTALL || act == ACT_BOOTWEB)) {
			wchar_t wHost[64], url[128], msgTxt[256];
			GetWindowTextW(g_hIp, wHost, 64);
			_snwprintf(msgTxt, 256,
				   L"BootWeb 网页恢复控制台（http://%s/）已就绪！\n\n是否立即在浏览器中打开页面刷入固件？",
				   wHost);
			if (MessageBoxW(hwnd, msgTxt, L"操作完成", MB_YESNO | MB_ICONINFORMATION) == IDYES) {
				_snwprintf(url, 128, L"http://%s/", wHost);
				ShellExecuteW(hwnd, L"open", url, NULL, NULL, SW_SHOWNORMAL);
			}
		} else if (!ok) {
			MessageBoxW(hwnd, L"操作未成功，请查看下方日志中的具体报错信息。", L"操作失败", MB_ICONERROR);
		}
		return 0;
	}

	case WM_DESTROY:
		if (g_hFont)
			DeleteObject(g_hFont);
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, LPWSTR lpCmd, int nShow)
{
	WNDCLASSEXW wc;
	INITCOMMONCONTROLSEX icc;
	MSG msg;
	RECT rc = {0, 0, 718, 440};

	(void)hPrev;
	(void)lpCmd;

	if (flasher_net_init() != 0) {
		MessageBoxW(NULL, L"Winsock 网络初始化失败", L"错误", MB_ICONERROR);
		return 1;
	}

	icc.dwSize = sizeof(icc);
	icc.dwICC = ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES;
	InitCommonControlsEx(&icc);

	memset(&wc, 0, sizeof(wc));
	wc.cbSize = sizeof(wc);
	wc.lpfnWndProc = wnd_proc;
	wc.hInstance = hInst;
	wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
	wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
	wc.lpszClassName = L"ZTEBootWebFlasherClass";
	RegisterClassExW(&wc);

	AdjustWindowRectEx(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE, 0);
	CreateWindowExW(0, wc.lpszClassName, L"ZTE-BootWeb 网页版 U-Boot 刷机工具 v2.0",
			WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_VISIBLE,
			CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
			NULL, NULL, hInst, NULL);
	(void)nShow;

	while (GetMessageW(&msg, NULL, 0, 0) > 0) {
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}

	flasher_net_cleanup();
	return (int)msg.wParam;
}
