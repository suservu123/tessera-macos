#include "d3d12mtl_abi.h"

#include <cstdint>

typedef int32_t NTSTATUS;
typedef NTSTATUS (*unixlib_entry_t)(void *args);

namespace {
template <uint32_t Code> NTSTATUS entry(void *args) { return (NTSTATUS)d3d12mtl_backend_call(Code, args); }
}

extern "C" __attribute__((visibility("default")))
const unixlib_entry_t __wine_unix_call_funcs[D3DMTL_CALL_COUNT] = {
#define E(n) &entry<n>
    E(0), E(1), E(2), E(3), E(4), E(5), E(6), E(7), E(8), E(9), E(10), E(11), E(12), E(13), E(14),
    E(15), E(16), E(17), E(18), E(19), E(20), E(21), E(22), E(23), E(24), E(25), E(26), E(27), E(28), E(29), E(30), E(31),
    E(32), E(33), E(34), E(35), E(36), E(37), E(38), E(39), E(40), E(41), E(42), E(43), E(44), E(45), E(46),
#undef E
};
static_assert(D3DMTL_CALL_COUNT == 47, "update __wine_unix_call_funcs when call codes change");
