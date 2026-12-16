#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "airconv_public.h"

#define FUNCS(X) \
  X(Initialize) X(Destroy) X(Compile) X(GetCompiledBitcode) X(DestroyBitcode) X(GetErrorMessage) X(FreeError) \
  X(CompileTessellationPipelineHull) X(CompileTessellationPipelineDomain) X(CompileGeometryPipelineVertex) \
  X(CompileGeometryPipelineGeometry) X(GetArgumentsInfo)

#define DECL(n) static void *p_##n;
FUNCS(DECL)

static pthread_once_t once = PTHREAD_ONCE_INIT;
static int loaded;

static void
load_airconv(void) {
  char path[PATH_MAX];
  const char *env = getenv("TESSERA_D3D11_AIRCONV_PATH");
  if (env && *env) {
    snprintf(path, sizeof(path), "%s", env);
  } else {
    Dl_info info;
    if (!dladdr((const void *)&SM50Initialize, &info) || !info.dli_fname) {
      fprintf(stderr, "d3d11-d3d10: dladdr failed\n");
      return;
    }
    snprintf(path, sizeof(path), "%s", info.dli_fname);
    char *slash = strrchr(path, '/');
    if (slash)
      *slash = 0;
    else
      strcpy(path, ".");
    strncat(path, "/winemetal.so.protium", sizeof(path) - strlen(path) - 1);
  }
  void *h = dlopen(path, RTLD_LAZY | RTLD_LOCAL);
  if (!h) {
    fprintf(stderr, "d3d11-d3d10: cannot load %s: %s\n", path, dlerror());
    return;
  }
#define RESOLVE(n) p_##n = dlsym(h, "SM50" #n);
  FUNCS(RESOLVE)
  loaded = p_Initialize && p_Compile && p_GetArgumentsInfo;
  if (!loaded)
    fprintf(stderr, "d3d11-d3d10: %s does not export the SM50 API\n", path);
}

#define ENSURE() pthread_once(&once, load_airconv)

AIRCONV_API int
SM50Initialize(const void *b, size_t n, sm50_shader_t *s, struct MTL_SHADER_REFLECTION *r, sm50_error_t *e) {
  ENSURE();
  if (!p_Initialize) return 1;
  return ((int (*)(const void *, size_t, sm50_shader_t *, struct MTL_SHADER_REFLECTION *, sm50_error_t *))p_Initialize)(b, n, s, r, e);
}
AIRCONV_API void
SM50Destroy(sm50_shader_t s) {
  ENSURE();
  if (p_Destroy) ((void (*)(sm50_shader_t))p_Destroy)(s);
}
AIRCONV_API int
SM50Compile(sm50_shader_t s, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *a, const char *f, sm50_bitcode_t *b, sm50_error_t *e) {
  ENSURE();
  if (!p_Compile) return 1;
  return ((int (*)(sm50_shader_t, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *, const char *, sm50_bitcode_t *, sm50_error_t *))p_Compile)(s, a, f, b, e);
}
AIRCONV_API void
SM50GetCompiledBitcode(sm50_bitcode_t b, struct SM50_COMPILED_BITCODE *d) {
  ENSURE();
  if (p_GetCompiledBitcode) ((void (*)(sm50_bitcode_t, struct SM50_COMPILED_BITCODE *))p_GetCompiledBitcode)(b, d);
}
AIRCONV_API void
SM50DestroyBitcode(sm50_bitcode_t b) {
  ENSURE();
  if (p_DestroyBitcode) ((void (*)(sm50_bitcode_t))p_DestroyBitcode)(b);
}
AIRCONV_API size_t
SM50GetErrorMessage(sm50_error_t e, char *b, size_t n) {
  ENSURE();
  if (!p_GetErrorMessage) return 0;
  return ((size_t (*)(sm50_error_t, char *, size_t))p_GetErrorMessage)(e, b, n);
}
AIRCONV_API void
SM50FreeError(sm50_error_t e) {
  ENSURE();
  if (p_FreeError) ((void (*)(sm50_error_t))p_FreeError)(e);
}
AIRCONV_API int
SM50CompileTessellationPipelineHull(sm50_shader_t v, sm50_shader_t h, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *a, const char *f, sm50_bitcode_t *b, sm50_error_t *e) {
  ENSURE();
  if (!p_CompileTessellationPipelineHull) return 1;
  return ((int (*)(sm50_shader_t, sm50_shader_t, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *, const char *, sm50_bitcode_t *, sm50_error_t *))p_CompileTessellationPipelineHull)(v, h, a, f, b, e);
}
AIRCONV_API int
SM50CompileTessellationPipelineDomain(sm50_shader_t h, sm50_shader_t d, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *a, const char *f, sm50_bitcode_t *b, sm50_error_t *e) {
  ENSURE();
  if (!p_CompileTessellationPipelineDomain) return 1;
  return ((int (*)(sm50_shader_t, sm50_shader_t, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *, const char *, sm50_bitcode_t *, sm50_error_t *))p_CompileTessellationPipelineDomain)(h, d, a, f, b, e);
}
AIRCONV_API int
SM50CompileGeometryPipelineVertex(sm50_shader_t v, sm50_shader_t g, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *a, const char *f, sm50_bitcode_t *b, sm50_error_t *e) {
  ENSURE();
  if (!p_CompileGeometryPipelineVertex) return 1;
  return ((int (*)(sm50_shader_t, sm50_shader_t, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *, const char *, sm50_bitcode_t *, sm50_error_t *))p_CompileGeometryPipelineVertex)(v, g, a, f, b, e);
}
AIRCONV_API int
SM50CompileGeometryPipelineGeometry(sm50_shader_t v, sm50_shader_t g, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *a, const char *f, sm50_bitcode_t *b, sm50_error_t *e) {
  ENSURE();
  if (!p_CompileGeometryPipelineGeometry) return 1;
  return ((int (*)(sm50_shader_t, sm50_shader_t, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *, const char *, sm50_bitcode_t *, sm50_error_t *))p_CompileGeometryPipelineGeometry)(v, g, a, f, b, e);
}
AIRCONV_API void
SM50GetArgumentsInfo(sm50_shader_t s, struct MTL_SM50_SHADER_ARGUMENT *c, struct MTL_SM50_SHADER_ARGUMENT *a) {
  ENSURE();
  if (p_GetArgumentsInfo) ((void (*)(sm50_shader_t, struct MTL_SM50_SHADER_ARGUMENT *, struct MTL_SM50_SHADER_ARGUMENT *))p_GetArgumentsInfo)(s, c, a);
}
