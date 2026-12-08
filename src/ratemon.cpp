// Rate Monitor: per-client log of server rate limits, client rate cvars and what the server actually applies/measures.
// Values are taken from the same places ReHLDS uses them (see README.md for the source references).
#include "precompiled.h"

#include <algorithm>
#include <cmath>

namespace {

constexpr int kMaxClients = 32;
constexpr int kQueryBase = 0x52A70000;   // our pfnQueryClientCvarValue2 request IDs: base | slot << 8 | cvar
constexpr int kQueryMask = 0xFFFF0000;
constexpr int kMaxDroppedCmds = 24;      // MAX_DROPPED_CMDS in ReHLDS sv_user
constexpr int kFlowOutgoing = 0;         // FLOW_OUTGOING
constexpr int kFlowIncoming = 1;         // FLOW_INCOMING
constexpr float kEngineMinRate = 1000.0f;    // MIN_RATE
constexpr float kEngineMaxRate = 100000.0f;  // MAX_RATE

enum ClientCvar { CV_RATE, CV_UPDATERATE, CV_CMDRATE, CV_INTERP, CV_FPSMAX, CV_FPSOVERRIDE, CV_DEVELOPER, CV_CMDBACKUP, CV_COUNT };
const char* const kClientCvarNames[CV_COUNT] = {
	"rate", "cl_updaterate", "cl_cmdrate", "ex_interp", "fps_max", "fps_override", "developer", "cl_cmdbackup",
};

cvar_t cv_enable_reg       = { "rm_enable", "1", 0, 1.0f, nullptr };
cvar_t cv_window_reg       = { "rm_window", "5", 0, 5.0f, nullptr };
cvar_t cv_warmup_reg       = { "rm_warmup", "3", 0, 3.0f, nullptr };
cvar_t cv_log_interval_reg = { "rm_log_interval", "0", 0, 0.0f, nullptr };
cvar_t cv_change_pct_reg   = { "rm_change_pct", "5", 0, 5.0f, nullptr };
cvar_t cv_log_reg          = { "rm_log", "0", 0, 0.0f, nullptr };
cvar_t cv_overlay_reg      = { "rm_overlay", "1", 0, 1.0f, nullptr };
cvar_t cv_overlay_hz_reg   = { "rm_overlay_hz", "20", 0, 20.0f, nullptr };
cvar_t cv_overlay_win_reg  = { "rm_overlay_window", "1", 0, 1.0f, nullptr };
cvar_t* cv_enable;
cvar_t* cv_window;
cvar_t* cv_warmup;
cvar_t* cv_log_interval;
cvar_t* cv_change_pct;
cvar_t* cv_log;
cvar_t* cv_overlay;
cvar_t* cv_overlay_hz;
cvar_t* cv_overlay_window;

// User message with the live values for the client overlay (ratemon_vis.asi). Sent only to clients whose
// userinfo has "_rm" set by that ASI, so a client without it never gets a message it cannot read.
constexpr char kOverlayMsgName[] = "RateMon";
constexpr int kOverlayVersion = 1;
constexpr int kMsgOneUnreliable = 8;     // MSG_ONE_UNRELIABLE
int g_overlayMsgId;
double g_overlayReadyAt;                 // a message registered mid-map reaches the clients reliably: wait a little

// ---- time ----

double g_qpcToSec;

double Now()
{
	LARGE_INTEGER c;
	QueryPerformanceCounter(&c);
	return (double)c.QuadPart * g_qpcToSec;
}

// ---- log writer (disk I/O off the server thread) ----

CRITICAL_SECTION g_logLock;
std::string g_logQueue;
HANDLE g_logEvent;
HANDLE g_logThread;
volatile LONG g_logStop;
char g_logPath[MAX_PATH];

DWORD WINAPI LogThreadProc(void*)
{
	for (;;) {
		WaitForSingleObject(g_logEvent, INFINITE);
		std::string chunk;
		EnterCriticalSection(&g_logLock);
		chunk.swap(g_logQueue);
		LeaveCriticalSection(&g_logLock);

		if (!chunk.empty()) {
			FILE* f = fopen(g_logPath, "ab");
			if (f) {
				fseek(f, 0, SEEK_END);
				if (ftell(f) == 0)
					fwrite("\xEF\xBB\xBF", 1, 3, f); // UTF-8 BOM, the labels are Russian
				fwrite(chunk.data(), 1, chunk.size(), f);
				fclose(f);
			}
		}
		if (g_logStop)
			return 0;
	}
}

void LogWrite(const std::string& text)
{
	EnterCriticalSection(&g_logLock);
	g_logQueue += text;
	LeaveCriticalSection(&g_logLock);
	SetEvent(g_logEvent);
}

std::string Fmt(const char* fmt, ...)
{
	char buf[2048];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	return buf;
}

std::string TimeStamp()
{
	SYSTEMTIME st;
	GetLocalTime(&st);
	return Fmt("[%04u-%02u-%02u %02u:%02u:%02u.%03u]", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
}

// Shortest exact text for a cvar value: 100000, 0.5, 0.01
std::string Num(double v)
{
	return Fmt("%g", v);
}

// ---- server cvars ----

struct ServerCvar {
	const char* name;
	cvar_t* ptr;
};

enum ServerCvarId {
	SV_MINRATE, SV_MAXRATE, SV_MINUPD, SV_MAXUPD, SV_LAN, SV_LANRATE, SYS_TICRATE,
	SV_UNLAG, SV_MAXUNLAG, SV_UNLAGPUSH, SV_MOVECMD_AVG, SV_MOVECMD_BURST, SV_COUNT
};

ServerCvar g_svCvars[SV_COUNT] = {
	{ "sv_minrate" }, { "sv_maxrate" }, { "sv_minupdaterate" }, { "sv_maxupdaterate" },
	{ "sv_lan" }, { "sv_lan_rate" }, { "sys_ticrate" },
	{ "sv_unlag" }, { "sv_maxunlag" }, { "sv_unlagpush" },
	{ "sv_rehlds_movecmdrate_max_avg" }, { "sv_rehlds_movecmdrate_max_burst" },
};

cvar_t* SvCvar(ServerCvarId id)
{
	ServerCvar& c = g_svCvars[id];
	if (!c.ptr) // not cached yet, or registered later than us
		c.ptr = g_engfuncs.pfnCVarGetPointer(c.name);
	return c.ptr;
}

float SvValue(ServerCvarId id)
{
	cvar_t* c = SvCvar(id);
	return c ? c->value : 0.0f;
}

std::string SvText(ServerCvarId id)
{
	cvar_t* c = SvCvar(id);
	return c ? Num(c->value) : std::string("-");
}

// ---- per-client state ----

// Everything counted during one measurement window.
struct Counters {
	double start;
	uint32_t serverFrames;
	uint32_t movePackets;     // clc_move packets (SV_ParseMove -> SV_EstablishTimeBase)
	uint32_t newCmds;         // new usercmds in them = client frames
	uint32_t recoveredCmds;   // lost commands restored from cl_cmdbackup
	uint32_t repeatedCmds;    // lost commands the server replaced with the last command
	uint32_t zeroMsecCmds;    // msec 0: paused / FL_FROZEN (server clears them) or client fps > 1000
	uint64_t msecSum;
	uint32_t msecCmds;
	int lerpMin, lerpMax;
	int64_t lerpSum;
	uint32_t lerpCount;
	uint32_t snapshots;       // world updates actually sent (SV_CreatePacketEntities)
	uint32_t chokes;          // updates due but held back by the rate (cl->chokecount)
	uint32_t outPackets, inPackets;
	uint32_t lostCmds;        // client commands lost on the way (net_drop): the client's sequence counts commands, not packets
	uint64_t outBytes, inBytes;
};

// What one closed window measured, plus what the engine applies at that moment.
struct Real {
	double seconds;
	double serverFps;
	double movePps, inPps, outPps, snapPps, chokePps;
	double inKBps, outKBps, inLossPct;
	double fps, fpsByMsec, cmdsPerPacket;
	uint32_t recovered, repeated, zeroMsec;
	bool hasLerp;
	int lerpMin, lerpMax;
	double lerpAvg;
	int lerpNow;
	double appliedRate, throttleRate;
	bool loopbackUnchoked;
	double interval;
	bool lagComp;
	double unlagInterpMs, latencyMs, rewindMs;
	bool netchanOk;
};

struct Client {
	bool tracking;
	bool freshConnection;
	int userId;               // survives a map change (ClientConnect runs again with the same userid)
	IGameClient* gc;
	netchan_t* chan;          // null if the layout check failed
	double warmupUntil;
	Counters c;
	int lastOutCurrent, lastInCurrent, lastChoke;
	int windowsClosed;

	char cvar[CV_COUNT][64];
	bool cvarAnswered[CV_COUNT];

	bool hasReal;
	Real real;

	bool logged;
	double lastLogTime;
	std::string loggedServerKey, loggedClientKey, loggedAppliedKey;
	double loggedSnapPps, loggedMovePps, loggedFps;
};

// Timestamps of the last events, for the live (sliding window) values of the overlay.
template <int N>
struct EventRing {
	static_assert((N & (N - 1)) == 0, "power of two");
	double time[N];
	uint32_t weight[N];
	int head;
	int count;
	uint64_t sum;

	void Clear() { head = count = 0; sum = 0; }
	void PopFront()
	{
		sum -= weight[head];
		head = (head + 1) & (N - 1);
		count--;
	}
	void Push(double t, uint32_t w)
	{
		if (count == N) // too many events for the window: the oldest go, the rate below stays exact
			PopFront();
		int i = (head + count) & (N - 1);
		time[i] = t;
		weight[i] = w;
		sum += w;
		count++;
	}
	void Prune(double cutoff)
	{
		while (count && time[head] < cutoff)
			PopFront();
	}
	double First() const { return time[head]; }
	double Last() const { return time[(head + count - 1) & (N - 1)]; }
	uint32_t FirstWeight() const { return weight[head]; }

	// Per second: what came after the first event, over the time from the first to the last one (exact for a steady
	// stream, unlike count / window). When the events stop, the time runs to now so the value falls.
	double Rate(double now, double window, bool weighted) const
	{
		double amount = weighted ? (double)sum : (double)count;
		if (count < 2)
			return amount / window;
		double span = Last() - First();
		if (span <= 0.0)
			return amount / window;
		double perEvent = span / (count - 1);
		if (now - Last() > 2.0 * perEvent)
			span = now - First();
		return (amount - (weighted ? FirstWeight() : 1)) / span;
	}
};

struct ClientRings {
	EventRing<2048> moves;    // clc_move packets, weight = client frames in them
	EventRing<2048> snaps;    // world updates sent
	EventRing<2048> chokes;   // frames with an update held back by the rate
	EventRing<2048> inOk;     // clc_move packets, weight = new commands in them
	EventRing<2048> inLost;   // clc_move packets after a gap, weight = commands lost (net_drop)

	void Clear()
	{
		moves.Clear();
		snaps.Clear();
		chokes.Clear();
		inOk.Clear();
		inLost.Clear();
	}
};

Client g_clients[kMaxClients];
ClientRings g_rings[kMaxClients];
double g_nextOverlay[kMaxClients];
EventRing<16384> g_frames;    // server frames (StartFrame)
uint32_t g_serverFrames;
bool g_paused;                // rm_enable 0: per-frame samples stopped, baselines are stale
bool g_netchanLayoutWarned;

int SlotOf(const edict_t* ed)
{
	int idx = g_engfuncs.pfnIndexOfEdict(ed) - 1;
	return (idx >= 0 && idx < kMaxClients && idx < gpGlobals->maxClients) ? idx : -1;
}

// IGameClient exposes netchan_t only to ReHLDS itself; derive it from &netchan.remote_address and
// verify against &netchan.message so a different struct layout is detected instead of read as garbage.
netchan_t* ResolveNetchan(IGameClient* gc)
{
	INetChan* nc = gc->GetNetChan();
	if (!nc)
		return nullptr;
	char* base = (char*)nc->GetRemoteAdr() - offsetof(netchan_t, remote_address);
	if ((char*)nc->GetMessageBuf() != base + offsetof(netchan_t, message)) {
		if (!g_netchanLayoutWarned) {
			g_netchanLayoutWarned = true;
			LOG_ERROR(PLID, "netchan_t layout mismatch: rate/bytes/packet counters disabled");
		}
		return nullptr;
	}
	return (netchan_t*)base;
}

void ResetCounters(Client& cl, double now)
{
	memset(&cl.c, 0, sizeof(cl.c));
	cl.c.start = now;
	cl.c.lerpMin = INT32_MAX;
	cl.c.lerpMax = INT32_MIN;
}

void QueryClientCvars(int slot)
{
	edict_t* ed = g_engfuncs.pfnPEntityOfEntIndex(slot + 1);
	for (int i = 0; i < CV_COUNT; i++)
		g_engfuncs.pfnQueryClientCvarValue2(ed, kClientCvarNames[i], kQueryBase | (slot << 8) | i);
}

void StartTracking(int slot, bool freshConnection)
{
	Client& cl = g_clients[slot];
	IGameClient* gc = g_RehldsSvs->GetClient(slot);
	if (!gc || gc->IsFakeClient() || gc->IsProxy()) {
		cl.tracking = false;
		return;
	}

	if (freshConnection) {
		cl = Client();
		for (auto& v : cl.cvar)
			strcpy(v, "?");
	}

	double now = Now();
	cl.tracking = true;
	cl.gc = gc;
	cl.chan = ResolveNetchan(gc);
	cl.warmupUntil = now + std::max(0.0f, cv_warmup->value);
	cl.windowsClosed = 0;
	cl.hasReal = false;
	if (cl.chan) {
		cl.lastOutCurrent = cl.chan->flow[kFlowOutgoing].current;
		cl.lastInCurrent = cl.chan->flow[kFlowIncoming].current;
	}
	cl.lastChoke = gc->GetChokeCount();
	ResetCounters(cl, now);
	cl.c.serverFrames = 0;
	g_rings[slot].Clear();
	g_nextOverlay[slot] = now;
	QueryClientCvars(slot);
}

// Called every server frame (StartFrame runs after SV_ReadPackets and before SV_SendClientMessages, so each
// sample covers exactly one send pass and one receive pass of the engine).
void SampleFrame(Client& cl, ClientRings& rings, double now)
{
	Counters& c = cl.c;
	c.serverFrames++;

	// chokecount: +1 for each update held back by the rate, reset to 0 when an update is sent (svc_choke).
	// One client gets at most one of the two per frame, so a per-frame sample sees every increment.
	int choke = cl.gc->GetChokeCount();
	if (choke > cl.lastChoke) {
		c.chokes += choke - cl.lastChoke;
		rings.chokes.Push(now, choke - cl.lastChoke);
	}
	cl.lastChoke = choke;

	netchan_t* ch = cl.chan;
	if (!ch)
		return;

	const flow_t& out = ch->flow[kFlowOutgoing];
	int newOut = out.current - cl.lastOutCurrent;
	if (newOut > 0) {
		c.outPackets += newOut;
		for (int k = std::max(cl.lastOutCurrent, out.current - MAX_LATENT); k < out.current; k++)
			c.outBytes += out.stats[k & (MAX_LATENT - 1)].size;
	}
	cl.lastOutCurrent = out.current;

	const flow_t& in = ch->flow[kFlowIncoming];
	int newIn = in.current - cl.lastInCurrent;
	if (newIn > 0) {
		c.inPackets += newIn;
		for (int k = std::max(cl.lastInCurrent, in.current - MAX_LATENT); k < in.current; k++)
			c.inBytes += in.stats[k & (MAX_LATENT - 1)].size;
	}
	cl.lastInCurrent = in.current;
}

// SV_GetUnlagTargetTime: the interpolation the lag compensation rewinds by, in seconds
float UnlagInterp(double interval, int lerpMsec)
{
	float interp = lerpMsec / 1000.0f;
	if (interp > 0.1f)
		interp = 0.1f;
	if (interval > interp)
		interp = (float)interval;
	return interp;
}

bool LagCompensationActive(IGameClient* gc)
{
	DLL_FUNCTIONS* api = gpGamedllFuncs ? gpGamedllFuncs->dllapi_table : nullptr;
	if (api && api->pfnAllowLagCompensation && !api->pfnAllowLagCompensation())
		return false;
	if (SvValue(SV_UNLAG) == 0.0f || gpGlobals->maxClients <= 1)
		return false;
	return gc->IsClientPredictingWeapons() && gc->IsClientLagCompensation() && gc->IsActive();
}

Real Compute(const Client& cl, double now)
{
	const Counters& c = cl.c;
	Real r{};
	r.seconds = now - c.start;
	double t = r.seconds > 0 ? r.seconds : 1.0;

	r.serverFps = c.serverFrames / t;
	r.movePps = c.movePackets / t;
	r.snapPps = c.snapshots / t;
	r.chokePps = c.chokes / t;
	r.recovered = c.recoveredCmds;
	r.repeated = c.repeatedCmds;
	r.zeroMsec = c.zeroMsecCmds;
	r.fps = (c.newCmds + c.recoveredCmds) / t;
	r.fpsByMsec = c.msecSum ? c.msecCmds * 1000.0 / (double)c.msecSum : 0.0;
	r.cmdsPerPacket = c.movePackets ? (double)c.newCmds / c.movePackets : 0.0;
	uint32_t sentCmds = c.newCmds + c.lostCmds;
	r.inLossPct = sentCmds ? 100.0 * c.lostCmds / sentCmds : 0.0;

	r.hasLerp = c.lerpCount > 0;
	if (r.hasLerp) {
		r.lerpMin = c.lerpMin;
		r.lerpMax = c.lerpMax;
		r.lerpAvg = (double)c.lerpSum / c.lerpCount;
	}

	IGameClient* gc = cl.gc;
	r.netchanOk = cl.chan != nullptr;
	if (cl.chan) {
		r.inPps = c.inPackets / t;
		r.outPps = c.outPackets / t;
		r.inKBps = c.inBytes / t / 1000.0;
		r.outKBps = c.outBytes / t / 1000.0;

		// Netchan_Transmit: with sv_lan 1 and sv_lan_rate > MIN_RATE the bandwidth limit is sv_lan_rate, not chan->rate
		r.appliedRate = cl.chan->rate;
		r.throttleRate = (SvValue(SV_LAN) != 0.0f && SvValue(SV_LANRATE) > kEngineMinRate) ? SvValue(SV_LANRATE) : cl.chan->rate;
		r.loopbackUnchoked = cl.chan->remote_address.type == NA_LOOPBACK;
	}

	r.interval = gc->GetNextMessageIntervalTime();
	usercmd_s* last = gc->GetLastCmd();
	r.lerpNow = last ? last->lerp_msec : 0;

	// SV_GetUnlagTargetTime
	r.lagComp = LagCompensationActive(gc);
	float interp = UnlagInterp(r.interval, r.lerpNow);
	float latency = gc->GetLatency();
	if (latency > 1.5f)
		latency = 1.5f;
	float maxunlag = SvValue(SV_MAXUNLAG);
	if (maxunlag > 0.0f && latency >= maxunlag)
		latency = maxunlag;
	double rewind = latency + interp - SvValue(SV_UNLAGPUSH);
	r.unlagInterpMs = interp * 1000.0;
	r.latencyMs = gc->GetLatency() * 1000.0;
	r.rewindMs = std::max(0.0, rewind) * 1000.0;
	return r;
}

std::string UserinfoValue(edict_t* ed, const char* key)
{
	const char* v = g_engfuncs.pfnInfoKeyValue(g_engfuncs.pfnGetInfoKeyBuffer(ed), key);
	return (v && v[0]) ? v : "-";
}

std::string CvarShown(const Client& cl, int i)
{
	if (!cl.cvarAnswered[i])
		return "нет ответа";
	if (!strcmp(cl.cvar[i], "Bad CVAR name"))
		return "нет у клиента";
	return cl.cvar[i];
}

// Line 1: limits the server imposes (only configuration, used for change detection).
std::string ServerLine()
{
	std::string s = "Сервер:         rate ";
	float minr = SvValue(SV_MINRATE), maxr = SvValue(SV_MAXRATE);
	s += (minr > 0 ? Num(minr) : std::string("-")) + ".." + (maxr > 0 ? Num(maxr) : std::string("-"));
	s += Fmt(" (движок %g..%g)", kEngineMinRate, kEngineMaxRate);

	float minu = SvValue(SV_MINUPD), maxu = SvValue(SV_MAXUPD);
	s += " | updaterate " + (minu != 0 ? Num(minu) : std::string("-")) + ".." + (maxu != 0 ? Num(maxu) : std::string("-"));
	s += " | cmdrate: лимита в движке нет";
	if (SvCvar(SV_MOVECMD_AVG))
		s += " (анти-флуд movecmdrate avg " + SvText(SV_MOVECMD_AVG) + " burst " + SvText(SV_MOVECMD_BURST) + ")";
	s += " | sv_lan " + SvText(SV_LAN);
	if (SvValue(SV_LAN) != 0.0f)
		s += " sv_lan_rate " + SvText(SV_LANRATE);
	s += " | sys_ticrate " + SvText(SYS_TICRATE);
	s += " | sv_unlag " + SvText(SV_UNLAG) + " sv_maxunlag " + SvText(SV_MAXUNLAG) + " sv_unlagpush " + SvText(SV_UNLAGPUSH);
	return s;
}

// Line 2: what the client has set (console cvars via query, plus what it put into userinfo).
std::string ClientLine(const Client& cl, edict_t* ed)
{
	std::string s = "Клиент:         rate " + CvarShown(cl, CV_RATE)
		+ " | cl_updaterate " + CvarShown(cl, CV_UPDATERATE)
		+ " | cl_cmdrate " + CvarShown(cl, CV_CMDRATE)
		+ " | ex_interp " + CvarShown(cl, CV_INTERP)
		+ " | fps_max " + CvarShown(cl, CV_FPSMAX)
		+ " (fps_override " + CvarShown(cl, CV_FPSOVERRIDE) + ", developer " + CvarShown(cl, CV_DEVELOPER) + ")"
		+ " | cl_cmdbackup " + CvarShown(cl, CV_CMDBACKUP);
	s += " | userinfo: rate " + UserinfoValue(ed, "rate") + " cl_updaterate " + UserinfoValue(ed, "cl_updaterate")
		+ " cl_lw " + UserinfoValue(ed, "cl_lw") + " cl_lc " + UserinfoValue(ed, "cl_lc");
	return s;
}

// Values the engine holds for the client right now (change detection without measurement noise).
std::string AppliedKey(const Real& r)
{
	return Fmt("%.0f|%.0f|%.9f|%d|%d", r.appliedRate, r.throttleRate, r.interval, r.lerpNow, r.lagComp ? 1 : 0);
}

// Line 3: what the server really works with.
std::string RealLine(const Real& r)
{
	std::string s = "Действительные: ";
	if (r.netchanOk) {
		s += Fmt("rate %.0f", r.appliedRate);
		if (r.throttleRate != r.appliedRate)
			s += Fmt(" (ограничение по sv_lan_rate %.0f)", r.throttleRate);
		if (r.loopbackUnchoked)
			s += " (loopback)";
		s += Fmt(" [выход %.2f КБ/с %.2f пак/с, вход %.2f КБ/с %.2f пак/с, потери команд от клиента %.2f%%, choke %.2f/с]",
			r.outKBps, r.outPps, r.inKBps, r.inPps, r.inLossPct, r.chokePps);
	}
	else {
		s += Fmt("rate n/a [choke %.2f/с]", r.chokePps);
	}

	s += Fmt(" | updaterate %.2f/с (применено %.3f = интервал %.3f мс + кадр сервера)",
		r.snapPps, r.interval > 0 ? 1.0 / r.interval : 0.0, r.interval * 1000.0);
	s += Fmt(" | cmdrate %.2f/с (команд в пакете %.2f)", r.movePps, r.cmdsPerPacket);

	if (r.hasLerp)
		s += Fmt(" | interp lerp_msec %d (окно %d..%d, ср %.2f)", r.lerpNow, r.lerpMin, r.lerpMax, r.lerpAvg);
	else
		s += Fmt(" | interp lerp_msec %d", r.lerpNow);
	if (r.lagComp)
		s += Fmt(", lag-comp вкл: interp %.2f мс, откат %.2f мс (latency %.2f)", r.unlagInterpMs, r.rewindMs, r.latencyMs);
	else
		s += ", lag-comp выкл";

	s += Fmt(" | fps %.2f (по msec %.2f", r.fps, r.fpsByMsec);
	if (r.recovered || r.repeated)
		s += Fmt(", из backup %u, повторено %u", r.recovered, r.repeated);
	if (r.zeroMsec)
		s += Fmt(", msec 0: %u", r.zeroMsec);
	s += ")";
	s += Fmt(" | fps сервера %.2f | окно %.3f с", r.serverFps, r.seconds);
	return s;
}

void WriteBlock(int slot, const char* reason)
{
	Client& cl = g_clients[slot];
	edict_t* ed = g_engfuncs.pfnPEntityOfEntIndex(slot + 1);

	const netadr_t* adr = cl.gc->GetNetChan() ? cl.gc->GetNetChan()->GetRemoteAdr() : nullptr;
	std::string ip = adr ? Fmt("%u.%u.%u.%u:%u", adr->ip[0], adr->ip[1], adr->ip[2], adr->ip[3],
		(unsigned)(((adr->port & 0xFF) << 8) | ((adr->port >> 8) & 0xFF))) : std::string("?");
	const char* auth = g_engfuncs.pfnGetPlayerAuthId(ed);

	std::string block = TimeStamp() + Fmt(" #%d \"%s\" %s %s | %s\n",
		g_engfuncs.pfnGetPlayerUserId(ed), cl.gc->GetName(), auth ? auth : "?", ip.c_str(), reason);
	block += "  " + ServerLine() + "\n";
	block += "  " + ClientLine(cl, ed) + "\n";
	block += "  " + RealLine(cl.real) + "\n";
	LogWrite(block);
}

bool Differs(double now, double was, double pct)
{
	if (was == 0.0)
		return now != 0.0;
	return std::abs(now - was) * 100.0 / was > pct;
}

void RememberLogged(Client& cl, int slot, double now)
{
	edict_t* ed = g_engfuncs.pfnPEntityOfEntIndex(slot + 1);
	cl.logged = true;
	cl.lastLogTime = now;
	cl.loggedServerKey = ServerLine();
	cl.loggedClientKey = ClientLine(cl, ed);
	cl.loggedAppliedKey = AppliedKey(cl.real);
	cl.loggedSnapPps = cl.real.snapPps;
	cl.loggedMovePps = cl.real.movePps;
	cl.loggedFps = cl.real.fps;
}

void CloseWindow(int slot, double now)
{
	Client& cl = g_clients[slot];
	cl.real = Compute(cl, now);
	cl.hasReal = true;
	cl.windowsClosed++;

	bool allAnswered = true;
	for (bool a : cl.cvarAnswered)
		allAnswered = allAnswered && a;

	std::string reason;
	if (!cl.logged) {
		// wait one extra window for the cvar answers
		if (allAnswered || cl.windowsClosed >= 2)
			reason = cl.freshConnection ? "вход" : "начало измерения";
	}
	else {
		edict_t* ed = g_engfuncs.pfnPEntityOfEntIndex(slot + 1);
		double pct = cv_change_pct->value;
		std::string what;
		if (ServerLine() != cl.loggedServerKey)
			what += " сервер";
		if (ClientLine(cl, ed) != cl.loggedClientKey)
			what += " клиент";
		if (AppliedKey(cl.real) != cl.loggedAppliedKey)
			what += " применённые";
		if (pct > 0 && (Differs(cl.real.snapPps, cl.loggedSnapPps, pct) || Differs(cl.real.movePps, cl.loggedMovePps, pct)
			|| Differs(cl.real.fps, cl.loggedFps, pct)))
			what += " измеренные";
		if (!what.empty())
			reason = "изменение:" + what;
		else if (cv_log_interval->value > 0 && now - cl.lastLogTime >= cv_log_interval->value)
			reason = "периодически";
	}

	if (!reason.empty()) {
		WriteBlock(slot, reason.c_str());
		RememberLogged(cl, slot, now);
		cl.freshConnection = false;
	}

	ResetCounters(cl, now);
	QueryClientCvars(slot); // answers arrive during the next window
}

// ---- ReHLDS hooks ----

void Hook_SV_EstablishTimeBase(IRehldsHook_SV_EstablishTimeBase* chain, IGameClient* gc, usercmd_s* cmds, int dropped, int numbackup, int numcmds)
{
	int slot = gc->GetId();
	if (slot >= 0 && slot < kMaxClients && g_clients[slot].tracking) {
		Counters& c = g_clients[slot].c;
		c.movePackets++;
		c.newCmds += numcmds;

		// SV_RunDroppedCmds: lost commands come from the packet's backup, beyond it the last command repeats
		int fromBackup = 0;
		if (dropped > 0 && dropped < kMaxDroppedCmds) {
			fromBackup = std::min(dropped, numbackup);
			c.recoveredCmds += fromBackup;
			c.repeatedCmds += dropped - fromBackup;
		}
		double now = Now();
		ClientRings& rings = g_rings[slot];
		rings.moves.Push(now, numcmds + fromBackup);
		rings.inOk.Push(now, numcmds);
		if (dropped > 0) {
			c.lostCmds += dropped;
			rings.inLost.Push(now, dropped);
		}

		for (int i = 0; i < numcmds; i++) {
			if (cmds[i].msec == 0) {
				c.zeroMsecCmds++;
				continue;
			}
			c.msecSum += cmds[i].msec;
			c.msecCmds++;
		}
		if (numcmds > 0) {
			int lerp = cmds[0].lerp_msec;
			c.lerpMin = std::min(c.lerpMin, lerp);
			c.lerpMax = std::max(c.lerpMax, lerp);
			c.lerpSum += lerp;
			c.lerpCount++;
		}
	}
	chain->callNext(gc, cmds, dropped, numbackup, numcmds);
}

int Hook_SV_CreatePacketEntities(IRehldsHook_SV_CreatePacketEntities* chain, sv_delta_s type, IGameClient* gc, packet_entities_s* to, sizebuf_s* msg)
{
	int slot = gc->GetId();
	if (slot >= 0 && slot < kMaxClients && g_clients[slot].tracking) {
		g_clients[slot].c.snapshots++;
		g_rings[slot].snaps.Push(Now(), 1);
	}
	return chain->callNext(type, gc, to, msg);
}

// ---- live overlay ----

void RegisterOverlayMessage()
{
	int id = g_engfuncs.pfnRegUserMsg(kOverlayMsgName, -1);
	if (id > 0 && id != g_overlayMsgId) {
		g_overlayMsgId = id;
		g_overlayReadyAt = Now() + 2.0;
	}
}

bool WantsOverlay(edict_t* ed)
{
	const char* v = g_engfuncs.pfnInfoKeyValue(g_engfuncs.pfnGetInfoKeyBuffer(ed), "_rm");
	return v && v[0] && strcmp(v, "0") != 0;
}

long Hundredths(double v)
{
	return v > 0.0 ? (long)(v * 100.0 + 0.5) : 0;
}

double OverlayWindow()
{
	return std::min(5.0f, std::max(0.2f, cv_overlay_window->value));
}

// Values over the last rm_overlay_window seconds, in a user message the client overlay draws.
void SendOverlay(int slot, double now)
{
	Client& cl = g_clients[slot];
	ClientRings& r = g_rings[slot];
	edict_t* ed = g_engfuncs.pfnPEntityOfEntIndex(slot + 1);
	if (!WantsOverlay(ed))
		return;

	double window = OverlayWindow();
	double cutoff = now - window;
	r.moves.Prune(cutoff);
	r.snaps.Prune(cutoff);
	r.chokes.Prune(cutoff);
	r.inOk.Prune(cutoff);
	r.inLost.Prune(cutoff);

	double clientFps = r.moves.Rate(now, window, true);
	double cmdRate = r.moves.Rate(now, window, false);
	double updRate = r.snaps.Rate(now, window, false);
	double serverFps = g_frames.Rate(now, window, false);

	double chokes = (double)r.chokes.sum;
	double due = chokes + r.snaps.count;
	double chokePct = due > 0 ? 100.0 * chokes / due : 0.0;
	double lost = (double)r.inLost.sum;
	double sentByClient = lost + r.inOk.sum;
	double lossUpPct = sentByClient > 0 ? 100.0 * lost / sentByClient : 0.0;
	int lossDownPct = std::min(100, std::max(0, (int)cl.gc->GetPacketLoss())); // what the client reports in clc_move

	enum { F_NETCHAN = 1, F_LANRATE = 2, F_LAGCOMP = 4, F_LOOPBACK = 8 };
	int flags = 0;
	long rate = 0;
	if (cl.chan) {
		flags |= F_NETCHAN;
		bool lan = SvValue(SV_LAN) != 0.0f && SvValue(SV_LANRATE) > kEngineMinRate;
		rate = (long)(lan ? SvValue(SV_LANRATE) : cl.chan->rate);
		if (lan)
			flags |= F_LANRATE;
		if (cl.chan->remote_address.type == NA_LOOPBACK)
			flags |= F_LOOPBACK;
	}

	usercmd_s* last = cl.gc->GetLastCmd();
	int lerp = last ? last->lerp_msec : 0;
	double interpMs = lerp;
	if (LagCompensationActive(cl.gc)) {
		flags |= F_LAGCOMP;
		interpMs = UnlagInterp(cl.gc->GetNextMessageIntervalTime(), lerp) * 1000.0;
	}

	g_engfuncs.pfnMessageBegin(kMsgOneUnreliable, g_overlayMsgId, nullptr, ed);
	g_engfuncs.pfnWriteByte(kOverlayVersion);
	g_engfuncs.pfnWriteByte(flags);
	g_engfuncs.pfnWriteLong(Hundredths(clientFps));
	g_engfuncs.pfnWriteLong(Hundredths(serverFps));
	g_engfuncs.pfnWriteLong(rate);
	g_engfuncs.pfnWriteLong(Hundredths(updRate));
	g_engfuncs.pfnWriteLong(Hundredths(cmdRate));
	g_engfuncs.pfnWriteLong(Hundredths(interpMs));
	g_engfuncs.pfnWriteShort(Hundredths(lossUpPct));
	g_engfuncs.pfnWriteByte(lossDownPct);
	g_engfuncs.pfnWriteShort(Hundredths(chokePct));
	g_engfuncs.pfnMessageEnd();
}

void Cmd_Status()
{
	int n = 0;
	for (int slot = 0; slot < kMaxClients; slot++) {
		Client& cl = g_clients[slot];
		if (!cl.tracking || !cl.hasReal)
			continue;
		WriteBlock(slot, "rm_status (последнее закрытое окно)");
		n++;
	}
	g_engfuncs.pfnServerPrint(Fmt("[RateMon] %d player(s) written to %s\n", n, g_logPath).c_str());
}

cvar_t* RegisterCvar(cvar_t* reg)
{
	g_engfuncs.pfnCVarRegister(reg);
	cvar_t* p = g_engfuncs.pfnCVarGetPointer(reg->name);
	return p ? p : reg;
}

} // namespace

bool RM_Attach()
{
	LARGE_INTEGER freq;
	QueryPerformanceFrequency(&freq);
	g_qpcToSec = 1.0 / (double)freq.QuadPart;

	HMODULE self = NULL;
	GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)&RM_Attach, &self);
	GetModuleFileNameA(self, g_logPath, sizeof(g_logPath));
	char* slash = strrchr(g_logPath, '\\');
	if (slash)
		slash[1] = '\0';
	strncat(g_logPath, "ratemon.log", sizeof(g_logPath) - strlen(g_logPath) - 1);

	InitializeCriticalSection(&g_logLock);
	g_logEvent = CreateEventA(NULL, FALSE, FALSE, NULL);
	g_logStop = 0;
	g_logThread = CreateThread(NULL, 0, LogThreadProc, NULL, 0, NULL);

	cv_enable = RegisterCvar(&cv_enable_reg);
	cv_window = RegisterCvar(&cv_window_reg);
	cv_warmup = RegisterCvar(&cv_warmup_reg);
	cv_log_interval = RegisterCvar(&cv_log_interval_reg);
	cv_change_pct = RegisterCvar(&cv_change_pct_reg);
	cv_log = RegisterCvar(&cv_log_reg);
	cv_overlay = RegisterCvar(&cv_overlay_reg);
	cv_overlay_hz = RegisterCvar(&cv_overlay_hz_reg);
	cv_overlay_window = RegisterCvar(&cv_overlay_win_reg);
	g_engfuncs.pfnAddServerCommand("rm_status", Cmd_Status);

	IRehldsServerData* sv = g_RehldsApi->GetServerData();
	if (sv && sv->IsActive()) // loaded mid-map: no ServerActivate before the next map
		RegisterOverlayMessage();

	g_RehldsHookchains->SV_EstablishTimeBase()->registerHook(Hook_SV_EstablishTimeBase);
	g_RehldsHookchains->SV_CreatePacketEntities()->registerHook(Hook_SV_CreatePacketEntities);

	// loaded mid-game (meta load): pick up players already on the server
	if (gpGlobals) {
		for (int slot = 0; slot < gpGlobals->maxClients && slot < kMaxClients; slot++) {
			IGameClient* gc = g_RehldsSvs->GetClient(slot);
			if (gc && gc->IsActive() && gc->IsSpawned()) {
				StartTracking(slot, true);
				g_clients[slot].freshConnection = true;
				g_clients[slot].userId = gc->GetUserID(); // so the next map is not taken for a new connection
			}
		}
	}
	return true;
}

void RM_Detach()
{
	g_RehldsHookchains->SV_EstablishTimeBase()->unregisterHook(Hook_SV_EstablishTimeBase);
	g_RehldsHookchains->SV_CreatePacketEntities()->unregisterHook(Hook_SV_CreatePacketEntities);
	for (auto& cl : g_clients)
		cl.tracking = false;

	InterlockedExchange(&g_logStop, 1);
	SetEvent(g_logEvent);
	WaitForSingleObject(g_logThread, 5000);
	CloseHandle(g_logThread);
	CloseHandle(g_logEvent);
	DeleteCriticalSection(&g_logLock);
}

void RM_StartFrame()
{
	g_serverFrames++;
	if (cv_enable->value == 0.0f) {
		g_paused = true;
		return;
	}
	if (g_paused) {
		// counters and flow/choke baselines went stale while disabled: start over for everyone being tracked
		g_paused = false;
		g_frames.Clear();
		for (int slot = 0; slot < kMaxClients; slot++) {
			if (g_clients[slot].tracking)
				StartTracking(slot, false);
		}
	}

	double now = Now();
	g_frames.Push(now, 1);
	g_frames.Prune(now - OverlayWindow());

	bool overlay = cv_overlay->value != 0.0f && g_overlayMsgId > 0 && now >= g_overlayReadyAt;
	double overlayStep = 1.0 / std::min(200.0f, std::max(1.0f, cv_overlay_hz->value));
	bool logging = cv_log->value != 0.0f;
	double window = std::max(1.0f, cv_window->value);
	for (int slot = 0; slot < kMaxClients; slot++) {
		Client& cl = g_clients[slot];
		if (!cl.tracking)
			continue;
		SampleFrame(cl, g_rings[slot], now);
		if (overlay && now >= g_nextOverlay[slot]) {
			SendOverlay(slot, now);
			g_nextOverlay[slot] = now + overlayStep;
		}
		if (!logging) {
			ResetCounters(cl, now); // log windows start fresh when rm_log is turned on
			continue;
		}
		if (now < cl.warmupUntil) {
			ResetCounters(cl, now); // connection settling: start the first window after warmup
			continue;
		}
		if (now - cl.c.start >= window)
			CloseWindow(slot, now);
	}
}

void RM_ServerActivatePost()
{
	// a new map: every connected client goes through ClientPutInServer again
	for (auto& cl : g_clients)
		cl.tracking = false;
	RegisterOverlayMessage();
}

void RM_ClientConnect(edict_t* ed)
{
	int slot = SlotOf(ed);
	if (slot < 0)
		return;
	Client& cl = g_clients[slot];
	int userId = g_engfuncs.pfnGetPlayerUserId(ed);
	cl.tracking = false;
	cl.freshConnection = cl.userId != userId;
	cl.userId = userId;
}

void RM_ClientPutInServerPost(edict_t* ed)
{
	int slot = SlotOf(ed);
	if (slot < 0)
		return;
	Client& cl = g_clients[slot];
	bool fresh = cl.freshConnection;
	int userId = cl.userId;
	StartTracking(slot, fresh);
	cl.freshConnection = fresh;
	cl.userId = userId;
}

void RM_ClientDisconnect(edict_t* ed)
{
	int slot = SlotOf(ed);
	if (slot < 0)
		return;
	Client& cl = g_clients[slot];
	if (cl.tracking && cl.logged)
		LogWrite(TimeStamp() + Fmt(" #%d \"%s\" | выход\n", g_engfuncs.pfnGetPlayerUserId(ed), cl.gc->GetName()));
	cl.tracking = false;
}

void RM_CvarValue2(const edict_t* ed, int requestID, const char* cvarName, const char* value)
{
	if ((requestID & kQueryMask) != kQueryBase)
		return;
	int slot = (requestID >> 8) & 0xFF;
	int idx = requestID & 0xFF;
	if (slot >= kMaxClients || idx >= CV_COUNT || SlotOf(ed) != slot)
		return;
	Client& cl = g_clients[slot];
	strncpy(cl.cvar[idx], value ? value : "", sizeof(cl.cvar[idx]) - 1);
	cl.cvar[idx][sizeof(cl.cvar[idx]) - 1] = '\0';
	cl.cvarAnswered[idx] = true;
}
