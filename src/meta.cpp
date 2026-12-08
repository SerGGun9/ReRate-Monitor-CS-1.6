// Metamod glue: plugin info, function tables, ReHLDS API lookup.
#include "precompiled.h"

enginefuncs_t g_engfuncs;
globalvars_t* gpGlobals;
meta_globals_t* gpMetaGlobals;
gamedll_funcs_t* gpGamedllFuncs;
mutil_funcs_t* gpMetaUtilFuncs;

IRehldsApi* g_RehldsApi;
IRehldsHookchains* g_RehldsHookchains;
IRehldsServerStatic* g_RehldsSvs;

plugin_info_t Plugin_info = {
	META_INTERFACE_VERSION,
	"ReRate Monitor",
	RM_VERSION,
	RM_DATE,
	"SerGGun9",
	"https://github.com/SerGGun9/ReRate-Monitor-CS-1.6",
	RM_LOGTAG,
	PT_STARTUP,
	PT_ANYTIME,
};

C_DLLEXPORT void WINAPI GiveFnptrsToDll(enginefuncs_t* pengfuncsFromEngine, globalvars_t* pGlobals)
{
	memcpy(&g_engfuncs, pengfuncsFromEngine, sizeof(enginefuncs_t));
	gpGlobals = pGlobals;
}

C_DLLEXPORT int Meta_Query(char* interfaceVersion, plugin_info_t** plinfo, mutil_funcs_t* pMetaUtilFuncs)
{
	*plinfo = &Plugin_info;
	gpMetaUtilFuncs = pMetaUtilFuncs;
	return TRUE;
}

// ---- game DLL hooks ----

static void StartFrame_Pre()
{
	RM_StartFrame();
	RETURN_META(MRES_IGNORED);
}

static qboolean ClientConnect_Pre(edict_t* ed, const char*, const char*, char*)
{
	RM_ClientConnect(ed);
	RETURN_META_VALUE(MRES_IGNORED, TRUE);
}

static void ClientDisconnect_Pre(edict_t* ed)
{
	RM_ClientDisconnect(ed);
	RETURN_META(MRES_IGNORED);
}

static void ClientPutInServer_Post(edict_t* ed)
{
	RM_ClientPutInServerPost(ed);
	RETURN_META(MRES_IGNORED);
}

static void ServerActivate_Post(edict_t*, int, int)
{
	RM_ServerActivatePost();
	RETURN_META(MRES_IGNORED);
}

static void CvarValue2_Pre(const edict_t* ed, int requestID, const char* cvarName, const char* value)
{
	RM_CvarValue2(ed, requestID, cvarName, value);
	RETURN_META(MRES_IGNORED);
}

static DLL_FUNCTIONS g_DllFuncs;
static DLL_FUNCTIONS g_DllFuncsPost;
static NEW_DLL_FUNCTIONS g_NewDllFuncs;

static int RM_GetEntityAPI2(DLL_FUNCTIONS* table, int* interfaceVersion)
{
	if (*interfaceVersion != INTERFACE_VERSION) {
		*interfaceVersion = INTERFACE_VERSION;
		return FALSE;
	}
	memset(&g_DllFuncs, 0, sizeof(g_DllFuncs));
	g_DllFuncs.pfnStartFrame = StartFrame_Pre;
	g_DllFuncs.pfnClientConnect = ClientConnect_Pre;
	g_DllFuncs.pfnClientDisconnect = ClientDisconnect_Pre;
	memcpy(table, &g_DllFuncs, sizeof(DLL_FUNCTIONS));
	return TRUE;
}

static int RM_GetEntityAPI2_Post(DLL_FUNCTIONS* table, int* interfaceVersion)
{
	if (*interfaceVersion != INTERFACE_VERSION) {
		*interfaceVersion = INTERFACE_VERSION;
		return FALSE;
	}
	memset(&g_DllFuncsPost, 0, sizeof(g_DllFuncsPost));
	g_DllFuncsPost.pfnClientPutInServer = ClientPutInServer_Post;
	g_DllFuncsPost.pfnServerActivate = ServerActivate_Post;
	memcpy(table, &g_DllFuncsPost, sizeof(DLL_FUNCTIONS));
	return TRUE;
}

static int RM_GetNewDLLFunctions(NEW_DLL_FUNCTIONS* table, int* interfaceVersion)
{
	if (*interfaceVersion != NEW_DLL_FUNCTIONS_VERSION) {
		*interfaceVersion = NEW_DLL_FUNCTIONS_VERSION;
		return FALSE;
	}
	memset(&g_NewDllFuncs, 0, sizeof(g_NewDllFuncs));
	g_NewDllFuncs.pfnCvarValue2 = CvarValue2_Pre;
	memcpy(table, &g_NewDllFuncs, sizeof(NEW_DLL_FUNCTIONS));
	return TRUE;
}

static META_FUNCTIONS gMetaFunctionTable = {
	NULL,
	NULL,
	RM_GetEntityAPI2,
	RM_GetEntityAPI2_Post,
	RM_GetNewDLLFunctions,
	NULL,
	NULL,
	NULL,
};

static bool RehldsApi_Init()
{
	const char* dllNames[] = { "swds.dll", "sw.dll", "hw.dll" };
	HMODULE engine = NULL;
	for (const char* name : dllNames) {
		engine = GetModuleHandleA(name);
		if (engine)
			break;
	}
	if (!engine)
		return false;

	typedef void* (*CreateInterfaceFn_t)(const char*, int*);
	CreateInterfaceFn_t factory = (CreateInterfaceFn_t)GetProcAddress(engine, "CreateInterface");
	if (!factory)
		return false;

	int ret = 0;
	g_RehldsApi = (IRehldsApi*)factory(VREHLDS_HLDS_API_VERSION, &ret);
	if (!g_RehldsApi)
		return false;
	if (g_RehldsApi->GetMajorVersion() != REHLDS_API_VERSION_MAJOR || g_RehldsApi->GetMinorVersion() < REHLDS_API_VERSION_MINOR)
		return false;

	g_RehldsHookchains = g_RehldsApi->GetHookchains();
	g_RehldsSvs = g_RehldsApi->GetServerStatic();
	return true;
}

C_DLLEXPORT int Meta_Attach(PLUG_LOADTIME now, META_FUNCTIONS* pFunctionTable, meta_globals_t* pMGlobals, gamedll_funcs_t* pGamedllFuncs)
{
	gpMetaGlobals = pMGlobals;
	gpGamedllFuncs = pGamedllFuncs;

	if (!RehldsApi_Init()) {
		LOG_ERROR(PLID, "ReHLDS API %d.%d+ not found, module disabled", REHLDS_API_VERSION_MAJOR, REHLDS_API_VERSION_MINOR);
		return FALSE;
	}
	if (!RM_Attach())
		return FALSE;

	memcpy(pFunctionTable, &gMetaFunctionTable, sizeof(META_FUNCTIONS));
	return TRUE;
}

C_DLLEXPORT int Meta_Detach(PLUG_LOADTIME now, PL_UNLOAD_REASON reason)
{
	RM_Detach();
	return TRUE;
}
