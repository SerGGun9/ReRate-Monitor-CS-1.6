// ratemon_vis.asi: draws the live values the server module (ratemon_mm.dll) measures for this client,
// net_graph style, in the bottom left corner. Loaded by Miles (mss32) like any .asi next to hl.exe.
// Works only with -insecure: it patches the engine's table of client.dll functions (HUD_Redraw), as hitbox_vis does.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

// ---- the engine's tables (cl_enginefunc_t / cldll_func_t, only the slots used here) ----

enum EngineSlot {
	ENG_GetScreenInfo = 12,
	ENG_RegisterVariable = 14,
	ENG_HookUserMsg = 18,
	ENG_ClientCmd = 20,
	ENG_DrawConsoleString = 27,
	ENG_DrawSetTextColor = 28,
	ENG_DrawConsoleStringLen = 29,
	ENG_ConsolePrint = 30,
};
constexpr int kClientRedrawSlot = 3; // cldll_func_t::pHudRedrawFunc

struct cvar_s {
	char* name;
	char* string;
	int flags;
	float value;
	cvar_s* next;
};

struct SCREENINFO {
	int iSize;
	int iWidth;
	int iHeight;
	int iFlags;
	int iCharHeight;
	short charWidths[256];
};

typedef int (*HudRedrawFn)(float time, int intermission);
typedef int (*UserMsgHookFn)(const char* name, int size, void* buf);

void** g_engine;          // cl_enginefunc_t in hw.dll
void** g_clientFuncs;     // cldll_func_t in hw.dll
HudRedrawFn g_prevRedraw;

template <typename T>
T Eng(int slot)
{
	return (T)g_engine[slot];
}

// ---- data from the server (user message "RateMon", see ratemon.cpp SendOverlay) ----

enum { F_NETCHAN = 1, F_LANRATE = 2, F_LAGCOMP = 4, F_LOOPBACK = 8 };

struct Live {
	int flags;
	double clientFps, serverFps;
	long rate;
	double upd, cmd, interpMs, lossUp, choke;
	int lossDown;
};

Live g_live;
ULONGLONG g_liveAt;       // GetTickCount64 of the last message, 0 = none yet
cvar_s* rm_overlay;
cvar_s* rm_overlay_x;
cvar_s* rm_overlay_y;
int g_sentFlag = -1;      // "_rm" value last put in userinfo

void FailLog(const char* text)
{
	char path[MAX_PATH];
	HMODULE self = NULL;
	GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)&FailLog, &self);
	GetModuleFileNameA(self, path, sizeof(path));
	char* dot = strrchr(path, '.');
	if (dot)
		strcpy(dot, ".log");
	FILE* f = fopen(path, "a");
	if (f) {
		fprintf(f, "%s\n", text);
		fclose(f);
	}
}

int32_t ReadLong(const uint8_t*& p)
{
	int32_t v;
	memcpy(&v, p, 4);
	p += 4;
	return v;
}

int ReadShort(const uint8_t*& p)
{
	uint16_t v;
	memcpy(&v, p, 2);
	p += 2;
	return v;
}

int MsgRateMon(const char*, int size, void* buf)
{
	const int kSize = 1 + 1 + 6 * 4 + 2 + 1 + 2;
	const uint8_t* p = (const uint8_t*)buf;
	if (size < kSize || p[0] != 1)
		return 1;
	p++;
	Live v;
	v.flags = *p++;
	v.clientFps = ReadLong(p) / 100.0;
	v.serverFps = ReadLong(p) / 100.0;
	v.rate = ReadLong(p);
	v.upd = ReadLong(p) / 100.0;
	v.cmd = ReadLong(p) / 100.0;
	v.interpMs = ReadLong(p) / 100.0;
	v.lossUp = ReadShort(p) / 100.0;
	v.lossDown = *p++;
	v.choke = ReadShort(p) / 100.0;
	g_live = v;
	g_liveAt = GetTickCount64();
	return 1;
}

// ---- drawing ----

struct Line {
	char text[96];
	float r, g, b;
};

void SetLine(Line& l, float r, float g, float b, const char* fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(l.text, sizeof(l.text), fmt, ap);
	va_end(ap);
	l.r = r;
	l.g = g;
	l.b = b;
}

void DrawOverlay()
{
	if (!g_liveAt || GetTickCount64() - g_liveAt > 2000)
		return; // no server module, or it stopped sending

	const Live& v = g_live;
	const float N = 0.9f;
	Line lines[7];
	int n = 0;
	SetLine(lines[n++], N, N, N, "fps: %.2f / %.2f", v.clientFps, v.serverFps);
	if (v.flags & F_NETCHAN)
		SetLine(lines[n++], N, N, N, "rate: %ld%s", v.rate, (v.flags & F_LANRATE) ? " (sv_lan_rate)" : (v.flags & F_LOOPBACK) ? " (loopback)" : "");
	else
		SetLine(lines[n++], N, N, N, "rate: n/a");
	SetLine(lines[n++], N, N, N, "upd: %.2f", v.upd);
	SetLine(lines[n++], N, N, N, "cmd: %.2f", v.cmd);
	if (v.flags & F_LAGCOMP)
		SetLine(lines[n++], N, N, N, "interp: %.2f ms", v.interpMs);
	else
		SetLine(lines[n++], N, N, N, "interp: %.0f ms (no lag comp)", v.interpMs);
	bool loss = v.lossUp > 0.0 || v.lossDown > 0;
	SetLine(lines[n++], loss ? 1.0f : N, loss ? 0.35f : N, loss ? 0.35f : N, "loss: up %.2f%% / down %d%%", v.lossUp, v.lossDown);
	bool choke = v.choke > 0.0;
	SetLine(lines[n++], choke ? 1.0f : N, choke ? 0.85f : N, choke ? 0.2f : N, "choke: %.2f%%", v.choke);

	SCREENINFO si;
	memset(&si, 0, sizeof(si));
	si.iSize = sizeof(si);
	Eng<int (*)(SCREENINFO*)>(ENG_GetScreenInfo)(&si);

	int w = 0, h = 0;
	Eng<void (*)(const char*, int*, int*)>(ENG_DrawConsoleStringLen)("0", &w, &h);
	if (h <= 0)
		h = si.iCharHeight > 0 ? si.iCharHeight : 14;

	int x = (int)rm_overlay_x->value;
	int y = si.iHeight - (int)rm_overlay_y->value - n * h;
	for (int i = 0; i < n; i++, y += h) {
		Eng<void (*)(float, float, float)>(ENG_DrawSetTextColor)(lines[i].r, lines[i].g, lines[i].b);
		Eng<int (*)(int, int, char*)>(ENG_DrawConsoleString)(x, y, lines[i].text);
	}
}

// pfnRegisterVariable returns null if the name is taken by something else: keep working with the default then
cvar_s* RegisterCvar(const char* name, const char* value)
{
	cvar_s* c = Eng<cvar_s* (*)(const char*, const char*, int)>(ENG_RegisterVariable)(name, value, 0);
	if (c)
		return c;
	static cvar_s fallback[3];
	static int used;
	cvar_s* f = &fallback[used++ % 3];
	f->value = (float)atof(value);
	return f;
}

// The main thread's first HUD_Redraw: cvars, the message hook, and "_rm" in userinfo (tells the server to send).
// The cvars appear only now, after config.cfg/autoexec.cfg have run, so the settings live in ratemon_vis.cfg.
void FirstRedraw()
{
	rm_overlay = RegisterCvar("rm_overlay", "1");
	rm_overlay_x = RegisterCvar("rm_overlay_x", "16");
	rm_overlay_y = RegisterCvar("rm_overlay_y", "120");
	Eng<int (*)(const char*, UserMsgHookFn)>(ENG_HookUserMsg)("RateMon", MsgRateMon);
	Eng<int (*)(const char*)>(ENG_ClientCmd)("exec ratemon_vis.cfg\n");
	Eng<void (*)(const char*)>(ENG_ConsolePrint)("[ratemon_vis] loaded: rm_overlay 0/1, rm_overlay_x, rm_overlay_y (ratemon_vis.cfg)\n");
}

int HudRedraw(float time, int intermission)
{
	int ret = g_prevRedraw(time, intermission);

	static bool initialized;
	if (!initialized) {
		initialized = true;
		FirstRedraw();
	}

	int flag = rm_overlay->value != 0.0f ? 1 : 0;
	if (flag != g_sentFlag) {
		g_sentFlag = flag;
		Eng<int (*)(const char*)>(ENG_ClientCmd)(flag ? "setinfo _rm 1\n" : "setinfo _rm 0\n");
	}
	if (flag)
		DrawOverlay();
	return ret;
}

// ---- finding the tables (the same place hitbox_vis uses) ----

bool ModuleRange(HMODULE m, const uint8_t*& begin, const uint8_t*& end)
{
	if (!m)
		return false;
	auto dos = (const IMAGE_DOS_HEADER*)m;
	auto nt = (const IMAGE_NT_HEADERS32*)((const uint8_t*)m + dos->e_lfanew);
	begin = (const uint8_t*)m;
	end = begin + nt->OptionalHeader.SizeOfImage;
	return true;
}

const uint8_t* Find(const uint8_t* begin, const uint8_t* end, const void* pattern, size_t size)
{
	for (const uint8_t* p = begin; p + size <= end; p++)
		if (*p == *(const uint8_t*)pattern && !memcmp(p, pattern, size))
			return p;
	return nullptr;
}

// In hw.dll: push "ScreenFade" ... push 7; push offset cl_enginefuncs; call [cl_funcs.pInitFunc]
bool FindTables(HMODULE engine)
{
	const uint8_t *begin, *end;
	if (!ModuleRange(engine, begin, end))
		return false;
	const uint8_t* str = Find(begin, end, "ScreenFade", 10);
	if (!str)
		return false;
	uint8_t push[5] = { 0x68 };
	uint32_t va = (uint32_t)(uintptr_t)str;
	memcpy(push + 1, &va, 4);
	const uint8_t* ref = Find(begin, end, push, sizeof(push));
	if (!ref || ref + 0x17 > end)
		return false;
	if (ref[0x0C] != 0x68 || ref[0x11] != 0xFF || ref[0x12] != 0x15)
		return false; // not the expected code: do nothing rather than patch the wrong place
	void** eng;
	void** cl;
	memcpy(&eng, ref + 0x0D, 4);
	memcpy(&cl, ref + 0x13, 4);
	if ((const uint8_t*)eng < begin || (const uint8_t*)eng >= end || (const uint8_t*)cl < begin || (const uint8_t*)cl >= end)
		return false;
	g_engine = eng;
	g_clientFuncs = cl;
	return true;
}

bool InModule(const void* p, HMODULE m)
{
	const uint8_t *begin, *end;
	return ModuleRange(m, begin, end) && (const uint8_t*)p >= begin && (const uint8_t*)p < end;
}

DWORD WINAPI InitThread(void*)
{
	HMODULE engine = NULL;
	for (int i = 0; i < 1200 && !engine; i++) { // up to 60 s
		engine = GetModuleHandleA("hw.dll");
		if (!engine)
			engine = GetModuleHandleA("sw.dll");
		if (!engine)
			Sleep(50);
	}
	if (!engine) {
		FailLog("ratemon_vis: hw.dll/sw.dll not found");
		return 0;
	}
	if (!FindTables(engine)) {
		FailLog("ratemon_vis: engine tables not found (unknown hw.dll build)");
		return 0;
	}

	void** slot = &g_clientFuncs[kClientRedrawSlot];
	for (int i = 0; i < 2400 && !*slot; i++) // client.dll not loaded yet: up to 120 s
		Sleep(50);
	if (!*slot) {
		FailLog("ratemon_vis: client.dll HUD_Redraw never set");
		return 0;
	}

	// hitbox_vis copies the table first and writes its hook later: patching between the two would lose ours,
	// so wait until its hook is in (the slot no longer points into client.dll), up to 10 s.
	if (GetModuleHandleA("hitbox_vis.asi")) {
		HMODULE client = GetModuleHandleA("client.dll");
		for (int i = 0; i < 200 && InModule(*slot, client); i++)
			Sleep(50);
	}

	DWORD old;
	VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old);
	g_prevRedraw = (HudRedrawFn)*slot;
	*slot = (void*)&HudRedraw;
	VirtualProtect(slot, sizeof(void*), old, &old);
	return 0;
}

bool InsecureLaunch()
{
	char cmd[4096];
	strncpy(cmd, GetCommandLineA(), sizeof(cmd) - 1);
	cmd[sizeof(cmd) - 1] = '\0';
	CharLowerA(cmd);
	return strstr(cmd, "-insecure") != nullptr;
}

} // namespace

// Miles loads every .asi as a RIB provider and calls this; nothing to provide.
extern "C" BOOL __stdcall RIB_Main(uint32_t, void*, void*, void*, void*)
{
	return TRUE;
}

BOOL WINAPI DllMain(HINSTANCE dll, DWORD reason, LPVOID)
{
	if (reason == DLL_PROCESS_ATTACH) {
		DisableThreadLibraryCalls(dll);
		if (!InsecureLaunch())
			return TRUE; // VAC-secured play: never touch the engine
		HANDLE t = CreateThread(NULL, 0, InitThread, NULL, 0, NULL);
		if (t)
			CloseHandle(t);
	}
	return TRUE;
}
