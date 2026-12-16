#include <stdint.h>
#include <stdio.h>
#include <windows.h>

typedef BOOL(__cdecl *init_fn)(void);
typedef void *(__cdecl *user_fn)(void);
typedef BOOL(__cdecl *logged_fn)(void *);
typedef uint64_t(__cdecl *id_fn)(void *);
typedef void(__cdecl *shutdown_fn)(void);

static FILE *g_log;
#define printf(...) do { fprintf(stdout, __VA_ARGS__); if (g_log) { fprintf(g_log, __VA_ARGS__); fflush(g_log); } } while (0)

int main(int argc, char **argv)
{
    g_log = fopen("C:\\steam_probe.log", "w");
    const char *path = argc > 1 ? argv[1] : "steam_api64.dll";
    HMODULE m = LoadLibraryA(path);
    if (!m) { printf("FAIL: LoadLibrary(%s): %lu\n", path, GetLastError()); return 1; }
    init_fn init = (init_fn)GetProcAddress(m, "SteamAPI_Init");
    if (!init) { printf("FAIL: no SteamAPI_Init\n"); return 1; }
    BOOL ok = init();
    printf("%s: SteamAPI_Init = %d\n", ok ? "ok  " : "FAIL", ok);
    if (!ok) return 1;
    void *user = NULL;
    static const char *versions[] = {"SteamAPI_SteamUser_v023", "SteamAPI_SteamUser_v022", "SteamAPI_SteamUser_v021",
                                     "SteamAPI_SteamUser_v020", "SteamAPI_SteamUser_v019"};
    for (int i = 0; i < 5 && !user; i++) {
        user_fn f = (user_fn)GetProcAddress(m, versions[i]);
        if (f) user = f();
    }
    logged_fn logged = (logged_fn)GetProcAddress(m, "SteamAPI_ISteamUser_BLoggedOn");
    id_fn id = (id_fn)GetProcAddress(m, "SteamAPI_ISteamUser_GetSteamID");
    if (user && logged && id)
        printf("ok  : logged on %d, Steam ID %s\n", logged(user), id(user) ? "present" : "missing");
    else
        printf("info: no flat ISteamUser API in this steam_api64.dll\n");
    shutdown_fn sd = (shutdown_fn)GetProcAddress(m, "SteamAPI_Shutdown");
    if (sd) sd();
    printf("steam_probe passed\n");
    return 0;
}
