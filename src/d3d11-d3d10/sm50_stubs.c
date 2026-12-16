#include "airconv_public.h"

AIRCONV_API int SM50Initialize(const void *b, size_t n, sm50_shader_t *s, struct MTL_SHADER_REFLECTION *r, sm50_error_t *e) { return 1; }
AIRCONV_API void SM50Destroy(sm50_shader_t s) {}
AIRCONV_API int SM50Compile(sm50_shader_t s, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *a, const char *f, sm50_bitcode_t *b, sm50_error_t *e) { return 1; }
AIRCONV_API void SM50GetCompiledBitcode(sm50_bitcode_t b, struct SM50_COMPILED_BITCODE *d) {}
AIRCONV_API void SM50DestroyBitcode(sm50_bitcode_t b) {}
AIRCONV_API size_t SM50GetErrorMessage(sm50_error_t e, char *b, size_t n) { return 0; }
AIRCONV_API void SM50FreeError(sm50_error_t e) {}
AIRCONV_API int SM50CompileTessellationPipelineHull(sm50_shader_t v, sm50_shader_t h, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *a, const char *f, sm50_bitcode_t *b, sm50_error_t *e) { return 1; }
AIRCONV_API int SM50CompileTessellationPipelineDomain(sm50_shader_t h, sm50_shader_t d, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *a, const char *f, sm50_bitcode_t *b, sm50_error_t *e) { return 1; }
AIRCONV_API int SM50CompileGeometryPipelineVertex(sm50_shader_t v, sm50_shader_t g, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *a, const char *f, sm50_bitcode_t *b, sm50_error_t *e) { return 1; }
AIRCONV_API int SM50CompileGeometryPipelineGeometry(sm50_shader_t v, sm50_shader_t g, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *a, const char *f, sm50_bitcode_t *b, sm50_error_t *e) { return 1; }
AIRCONV_API void SM50GetArgumentsInfo(sm50_shader_t s, struct MTL_SM50_SHADER_ARGUMENT *c, struct MTL_SM50_SHADER_ARGUMENT *a) {}
