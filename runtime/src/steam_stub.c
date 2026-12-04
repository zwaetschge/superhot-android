/*
 * steam_stub.c - Clean-room offline Steamworks.NET stub (CSteamworks / libsteam_api.so).
 *                Handles all Steamworks P/Invoke entry points cleanly offline with zero
 *                EntryPointNotFoundException.
 */
#define _GNU_SOURCE
#include "sh_rt.h"

static uint64_t native_ret0(void) { return 0; }
static uint64_t native_ret1(void) { return 1; }
static uint64_t native_ret_ptr(void) { static uint64_t dummy[64]; return (uint64_t)(uintptr_t)dummy; }
static uint64_t native_steam_id(void) { return 76561198000000001ULL; }
static uint64_t native_app_id(void) { return 322500ULL; }
static const char *native_persona(void) { return "Player"; }
static const char *native_lang(void) { return "english"; }
static const char *native_avail_langs(void) { return "english,german"; }
static const char *native_empty_str(void) { return ""; }

/* Resolver called by mono_bridge.c's mono_dl_fallback_register for CSteamworks/steam_api */
void *sh_steam_native_sym(const char *name)
{
    if (!name) return (void *)native_ret0;
    if (strcmp(name, "SteamAPI_RestartAppIfNecessary") == 0) return (void *)native_ret0;
    if (strcmp(name, "SteamAPI_Init") == 0 ||
        strcmp(name, "SteamAPI_InitSafe") == 0 ||
        strcmp(name, "SteamAPI_IsSteamRunning") == 0 ||
        strcmp(name, "SteamAPI_ISteamUser_BLoggedOn") == 0 ||
        strcmp(name, "SteamAPI_ISteamApps_BIsSubscribed") == 0 ||
        strcmp(name, "SteamAPI_ISteamApps_BIsSubscribedApp") == 0 ||
        strcmp(name, "SteamAPI_ISteamApps_BIsAppInstalled") == 0 ||
        strcmp(name, "SteamAPI_ISteamUserStats_RequestCurrentStats") == 0 ||
        strcmp(name, "SteamAPI_ISteamUserStats_StoreStats") == 0 ||
        strcmp(name, "SteamAPI_ISteamRemoteStorage_IsCloudEnabledForAccount") == 0 ||
        strcmp(name, "SteamAPI_ISteamRemoteStorage_IsCloudEnabledForApp") == 0 ||
        strcmp(name, "SteamAPI_GetHSteamUser") == 0 ||
        strcmp(name, "SteamAPI_GetHSteamPipe") == 0)
        return (void *)native_ret1;
    if (strcmp(name, "SteamClient") == 0 ||
        strncmp(name, "SteamAPI_ISteamClient_GetISteam", 31) == 0 ||
        strstr(name, "SteamInternal_CreateInterface") != NULL ||
        strstr(name, "SteamInternal_FindOrCreateUserInterface") != NULL ||
        strstr(name, "SteamInternal_ContextInit") != NULL)
        return (void *)native_ret_ptr;
    if (strcmp(name, "SteamAPI_ISteamUser_GetSteamID") == 0 ||
        strcmp(name, "SteamAPI_ISteamApps_GetAppOwner") == 0)
        return (void *)native_steam_id;
    if (strcmp(name, "SteamAPI_ISteamUtils_GetAppID") == 0)
        return (void *)native_app_id;
    if (strcmp(name, "SteamAPI_ISteamFriends_GetPersonaName") == 0)
        return (void *)native_persona;
    if (strcmp(name, "SteamAPI_ISteamApps_GetCurrentGameLanguage") == 0 ||
        strcmp(name, "SteamAPI_ISteamUtils_GetSteamUILanguage") == 0)
        return (void *)native_lang;
    if (strcmp(name, "SteamAPI_ISteamApps_GetAvailableGameLanguages") == 0)
        return (void *)native_avail_langs;
    if (strstr(name, "GetLaunchQueryParam") || strstr(name, "GetIPCountry"))
        return (void *)native_empty_str;
    return (void *)native_ret0;
}

static int32_t shim_steam_ret0(SeCpu *c) { return sh_ret(c, 0); }
static int32_t shim_steam_ret1(SeCpu *c) { return sh_ret(c, 1); }

uint64_t sh_steam_dlsym(const char *name)
{
    if (!name) return 0;
    if (strcmp(name, "SteamAPI_Init") == 0 || strcmp(name, "SteamAPI_IsSteamRunning") == 0)
        return sh_register_thunk(name, shim_steam_ret1);
    return sh_register_thunk(name, shim_steam_ret0);
}
