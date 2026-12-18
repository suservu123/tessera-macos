#pragma once
#include <functional>
#include <string>

namespace d3d12mtl::backend {

void install_compiler_guard();
bool run_compiler_guarded(const std::function<bool()> &fn, std::string &error_out, const char *what,
                          bool *out_faulted = nullptr);

}
