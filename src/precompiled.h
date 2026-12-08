#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stddef.h>
#include <stdint.h>
#include <string>

#include <extdll.h>
#include <meta_api.h>
#include <rehlds_api.h>
#include <net.h>
#include <usercmd.h>

#define RM_VERSION "1.0.0"
#define RM_DATE    "2026-12-08"
#define RM_LOGTAG  "RERATE"

// meta.cpp
extern IRehldsApi* g_RehldsApi;
extern IRehldsHookchains* g_RehldsHookchains;
extern IRehldsServerStatic* g_RehldsSvs;

// ratemon.cpp
bool RM_Attach();
void RM_Detach();
void RM_StartFrame();
void RM_ServerActivatePost();
void RM_ClientConnect(edict_t* ed);
void RM_ClientPutInServerPost(edict_t* ed);
void RM_ClientDisconnect(edict_t* ed);
void RM_CvarValue2(const edict_t* ed, int requestID, const char* cvarName, const char* value);
