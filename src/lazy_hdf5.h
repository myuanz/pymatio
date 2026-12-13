#pragma once

#include <nanobind/nanobind.h>

#include <string>

namespace pymatio {

std::string detect_mat_version(const std::string& path);

void register_lazy_bindings(nanobind::module_& m);

}  // namespace pymatio
