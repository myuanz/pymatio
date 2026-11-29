#pragma once

#include <nanobind/nanobind.h>

#include <filesystem>
#include <optional>
#include <string>

namespace pymatio {

void savemat(
    const std::filesystem::path& filename,
    const nanobind::object& mdict,
    bool appendmat = true,
    const std::string& format = "5",
    bool long_field_names = false,
    bool do_compression = false,
    const std::string& oned_as = "row",
    std::optional<std::string> header = std::nullopt
);

}  // namespace pymatio
