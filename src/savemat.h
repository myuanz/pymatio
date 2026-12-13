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

void create_empty_mat(
    const std::string& filename,
    const std::string& format = "5"
);

void write_var_to_mat(
    const std::string& filename,
    const std::string& var_name,
    nanobind::handle value,
    bool do_compression = true,
    const std::string& oned_as = "row"
);

bool delete_var_from_mat(
    const std::string& filename,
    const std::string& var_name
);

}  // namespace pymatio
