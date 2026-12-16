#ifndef __WINE_WINE_UNIXLIB_H
#define __WINE_WINE_UNIXLIB_H

#include <stdarg.h>
#include <stdint.h>
#include <windows.h>
#include <winternl.h>

typedef UINT64 unixlib_handle_t;

#ifdef __cplusplus
extern "C" {
#endif

extern unixlib_handle_t __wine_unixlib_handle;
extern NTSTATUS(WINAPI *__wine_unix_call_dispatcher)(unixlib_handle_t, unsigned int, void *);
extern NTSTATUS WINAPI __wine_init_unix_call(void);

#ifdef __arm64ec__
extern NTSTATUS __wine_unix_call_arm64ec(unixlib_handle_t handle, unsigned int code, void *args);
#define WINE_UNIX_CALL(code, args) __wine_unix_call_arm64ec(__wine_unixlib_handle, (code), (args))
#else
#define WINE_UNIX_CALL(code, args) __wine_unix_call_dispatcher(__wine_unixlib_handle, (code), (args))
#endif

#ifdef __cplusplus
}
#endif

#endif
