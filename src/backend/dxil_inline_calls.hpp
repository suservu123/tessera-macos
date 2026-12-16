#pragma once
#include <string>

namespace d3d12mtl::backend {

int rewrite_dxil_inline_calls(std::string &ir);

}
