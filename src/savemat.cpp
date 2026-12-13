#include "savemat.h"

#include <nanobind/ndarray.h>
#include <nanobind/stl/complex.h>
#include <nanobind/stl/filesystem.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/vector.h>

#include <matio.h>

#include <algorithm>
#include <cctype>
#include <complex>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "matio_utils.h"

namespace nb = nanobind;

namespace pymatio {
namespace {

struct SaveOptions {
    mat_ft mat_version = MAT_FT_MAT5;
    matio_compression compression = MAT_COMPRESSION_NONE;
    bool oned_as_column = false;
    bool long_field_names = false;
    size_t max_name_len = 31;
};

SaveOptions parse_save_options(
    const std::string& format,
    bool long_field_names,
    bool do_compression,
    const std::string& oned_as
) {
    SaveOptions opts;

    if (format == "5" || format == "mat5" || format == "v5") {
        opts.mat_version = MAT_FT_MAT5;
        opts.max_name_len = long_field_names ? 63 : 31;
    } else if (format == "7.3" || format == "73" || format == "mat73" || format == "v7.3") {
        opts.mat_version = MAT_FT_MAT73;
        opts.max_name_len = 63;
    } else if (format == "4" || format == "mat4" || format == "v4") {
        if (long_field_names) {
            throw nb::value_error("long_field_names is not supported for MAT4 format");
        }
        opts.mat_version = MAT_FT_MAT4;
        opts.max_name_len = 31;
    } else {
        throw nb::value_error(
            format_str("Unsupported MAT format '{}': expected '5', '7.3', or '4'", format).c_str()
        );
    }

    if (oned_as == "row") {
        opts.oned_as_column = false;
    } else if (oned_as == "column") {
        opts.oned_as_column = true;
    } else {
        throw nb::value_error(
            format_str("Invalid oned_as '{}': expected 'row' or 'column'", oned_as).c_str()
        );
    }

    opts.long_field_names = long_field_names;
    opts.compression = (do_compression && opts.mat_version != MAT_FT_MAT4)
        ? MAT_COMPRESSION_ZLIB
        : MAT_COMPRESSION_NONE;

    return opts;
}

bool warn_skipped_name(const std::string& msg) {
    if (PyErr_WarnEx(PyExc_RuntimeWarning, msg.c_str(), 2) < 0) {
        throw nb::python_error();
    }
    return false;
}

bool check_matlab_name(const std::string& name, const SaveOptions& opts, bool is_field) {
    if (name.empty()) {
        return warn_skipped_name("Skipping empty MATLAB variable/field name");
    }
    unsigned char first = static_cast<unsigned char>(name[0]);
    if (first == '_' || std::isdigit(first)) {
        return warn_skipped_name(
            format_str("Starting field name with a {} ({}) is not valid in MATLAB; skipping",
                        first == '_' ? "underscore" : "digit", name)
        );
    }
    if (is_field && name.size() > opts.max_name_len) {
        throw nb::value_error(
            format_str(
                "Field name '{}' exceeds maximum length {} (set long_field_names=True for up to 63)",
                name, opts.max_name_len
            ).c_str()
        );
    }
    return true;
}

std::vector<size_t> normalize_matlab_dims(const std::vector<size_t>& raw_dims, const SaveOptions& opts) {
    if (raw_dims.empty()) {
        return {1, 1};
    }
    if (raw_dims.size() == 1) {
        if (raw_dims[0] == 0) {
            return {0, 0};
        }
        return opts.oned_as_column
            ? std::vector<size_t>{raw_dims[0], 1}
            : std::vector<size_t>{1, raw_dims[0]};
    }
    if (opts.mat_version == MAT_FT_MAT4 && raw_dims.size() > 2) {
        throw nb::value_error("MAT4 format does not support arrays with more than 2 dimensions");
    }
    return raw_dims;
}

std::vector<size_t> extract_shape(nb::handle arr_obj) {
    nb::tuple shape_tuple = nb::cast<nb::tuple>(arr_obj.attr("shape"));
    std::vector<size_t> dims;
    dims.reserve(shape_tuple.size());
    for (nb::handle d : shape_tuple) {
        dims.push_back(nb::cast<size_t>(d));
    }
    return dims;
}

bool is_pure_ascii(std::string_view s) {
    for (unsigned char c : s) {
        if (c >= 0x80) {
            return false;
        }
    }
    return true;
}

std::string utf8_to_latin1(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        unsigned char b0 = static_cast<unsigned char>(s[i]);
        if (b0 < 0x80) {
            out.push_back(static_cast<char>(b0));
            ++i;
        } else if ((b0 & 0xE0) == 0xC0 && i + 1 < n) {
            unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            uint32_t cp = ((b0 & 0x1F) << 6) | (b1 & 0x3F);
            if (cp > 0xFF) {
                throw nb::value_error("MAT4 character arrays only support Latin-1 characters");
            }
            out.push_back(static_cast<char>(cp));
            i += 2;
        } else {
            throw nb::value_error("MAT4 character arrays only support Latin-1 characters");
        }
    }
    return out;
}

MatVarPtr pyobject_to_matvar(const char* name, nb::handle obj, const SaveOptions& opts);

MatVarPtr create_empty_double(const char* name) {
    size_t dims[2] = {0, 0};
    MatVarPtr var(Mat_VarCreate(name, MAT_C_DOUBLE, MAT_T_DOUBLE, 2, dims, nullptr, 0));
    if (!var) {
        throw std::runtime_error("Failed to create empty MAT double variable");
    }
    return var;
}

MatVarPtr create_char_rows(const char* name, const std::vector<std::string>& rows, const SaveOptions& opts) {
    if (rows.empty()) {
        size_t dims[2] = {0, 0};
        matio_types dtype = (opts.mat_version == MAT_FT_MAT73) ? MAT_T_UINT16 : MAT_T_UINT8;
        MatVarPtr var(Mat_VarCreate(name, MAT_C_CHAR, dtype, 2, dims, nullptr, 0));
        if (!var) {
            throw std::runtime_error("Failed to create empty MAT char variable");
        }
        return var;
    }

    if (opts.mat_version == MAT_FT_MAT4) {
        std::vector<std::string> latin1_rows;
        latin1_rows.reserve(rows.size());
        size_t max_cols = 0;
        for (const auto& r : rows) {
            latin1_rows.push_back(utf8_to_latin1(r));
            max_cols = std::max(max_cols, latin1_rows.back().size());
        }
        size_t dims[2] = {latin1_rows.size(), max_cols};
        if (max_cols == 0) {
            MatVarPtr var(Mat_VarCreate(name, MAT_C_CHAR, MAT_T_UINT8, 2, dims, nullptr, 0));
            if (!var) {
                throw std::runtime_error("Failed to create empty MAT4 char variable");
            }
            return var;
        }
        std::vector<uint8_t> buf(dims[0] * dims[1], static_cast<uint8_t>(' '));
        for (size_t r = 0; r < dims[0]; ++r) {
            for (size_t c = 0; c < latin1_rows[r].size(); ++c) {
                buf[r + c * dims[0]] = static_cast<uint8_t>(latin1_rows[r][c]);
            }
        }
        MatVarPtr var(Mat_VarCreate(name, MAT_C_CHAR, MAT_T_UINT8, 2, dims, buf.data(), 0));
        if (!var) {
            throw std::runtime_error("Failed to create MAT4 char variable");
        }
        return var;
    }

    bool all_ascii = true;
    for (const auto& r : rows) {
        if (!is_pure_ascii(r)) {
            all_ascii = false;
            break;
        }
    }

    if (opts.mat_version == MAT_FT_MAT5 && all_ascii) {
        size_t max_cols = 0;
        for (const auto& r : rows) {
            max_cols = std::max(max_cols, r.size());
        }
        size_t dims[2] = {rows.size(), max_cols};
        if (max_cols == 0) {
            MatVarPtr var(Mat_VarCreate(name, MAT_C_CHAR, MAT_T_UINT8, 2, dims, nullptr, 0));
            if (!var) {
                throw std::runtime_error("Failed to create empty MAT5 char variable");
            }
            return var;
        }
        std::vector<uint8_t> buf(dims[0] * dims[1], static_cast<uint8_t>(' '));
        for (size_t r = 0; r < dims[0]; ++r) {
            for (size_t c = 0; c < rows[r].size(); ++c) {
                buf[r + c * dims[0]] = static_cast<uint8_t>(rows[r][c]);
            }
        }
        MatVarPtr var(Mat_VarCreate(name, MAT_C_CHAR, MAT_T_UINT8, 2, dims, buf.data(), 0));
        if (!var) {
            throw std::runtime_error("Failed to create MAT5 ASCII char variable");
        }
        return var;
    }

    std::vector<std::vector<uint16_t>> u16_rows;
    u16_rows.reserve(rows.size());
    size_t max_cols = 0;
    for (const auto& r : rows) {
        u16_rows.push_back(utf8_to_utf16(r));
        max_cols = std::max(max_cols, u16_rows.back().size());
    }

    size_t dims[2] = {u16_rows.size(), max_cols};
    matio_types dtype = (opts.mat_version == MAT_FT_MAT73) ? MAT_T_UINT16 : MAT_T_UTF16;
    if (max_cols == 0) {
        MatVarPtr var(Mat_VarCreate(name, MAT_C_CHAR, dtype, 2, dims, nullptr, 0));
        if (!var) {
            throw std::runtime_error("Failed to create empty Unicode MAT char variable");
        }
        return var;
    }

    std::vector<uint16_t> buf(dims[0] * dims[1], static_cast<uint16_t>(' '));
    for (size_t r = 0; r < dims[0]; ++r) {
        for (size_t c = 0; c < u16_rows[r].size(); ++c) {
            buf[r + c * dims[0]] = u16_rows[r][c];
        }
    }
    MatVarPtr var(Mat_VarCreate(name, MAT_C_CHAR, dtype, 2, dims, buf.data(), 0));
    if (!var) {
        throw std::runtime_error("Failed to create Unicode MAT char variable");
    }
    return var;
}

template <typename T>
MatVarPtr create_complex_matvar(
    const char* name,
    matio_classes cls,
    matio_types dtype,
    const std::vector<size_t>& dims,
    const std::complex<T>* data,
    size_t num_elements
) {
    std::vector<size_t> dims_mut = dims;
    if (num_elements == 0) {
        mat_complex_split_t empty_split{nullptr, nullptr};
        MatVarPtr var(Mat_VarCreate(
            name, cls, dtype, static_cast<int>(dims_mut.size()), dims_mut.data(), &empty_split, MAT_F_COMPLEX
        ));
        if (!var) {
            throw std::runtime_error("Failed to create empty complex MAT variable");
        }
        return var;
    }

    std::vector<T> re(num_elements);
    std::vector<T> im(num_elements);
    for (size_t i = 0; i < num_elements; ++i) {
        re[i] = data[i].real();
        im[i] = data[i].imag();
    }
    mat_complex_split_t split{re.data(), im.data()};
    MatVarPtr var(Mat_VarCreate(
        name, cls, dtype, static_cast<int>(dims_mut.size()), dims_mut.data(), &split, MAT_F_COMPLEX
    ));
    if (!var) {
        throw std::runtime_error("Failed to create complex MAT variable");
    }
    return var;
}

MatVarPtr dict_to_matvar(const char* name, nb::handle dict_obj, const SaveOptions& opts) {
    if (opts.mat_version == MAT_FT_MAT4) {
        throw nb::value_error("MAT4 format does not support MATLAB structs (dict)");
    }

    std::vector<std::string> field_names;
    std::vector<nb::object> field_values;

    nb::object items = dict_obj.attr("items")();
    for (nb::handle pair_h : items) {
        nb::tuple pair = nb::cast<nb::tuple>(pair_h);
        nb::handle k = pair[0];
        nb::handle v = pair[1];
        if (!nb::isinstance<nb::str>(k)) {
            continue;
        }
        std::string fname = nb::cast<std::string>(k);
        if (!check_matlab_name(fname, opts, /*is_field=*/true)) {
            continue;
        }
        field_names.push_back(std::move(fname));
        field_values.push_back(nb::borrow<nb::object>(v));
    }

    size_t dims[2] = {1, 1};
    if (field_names.empty()) {
        MatVarPtr s(Mat_VarCreateStruct(name, 2, dims, nullptr, 0));
        if (!s) {
            throw std::runtime_error("Failed to create empty MAT struct");
        }
        return s;
    }

    std::vector<const char*> c_names;
    c_names.reserve(field_names.size());
    for (const auto& fn : field_names) {
        c_names.push_back(fn.c_str());
    }

    MatVarPtr s(Mat_VarCreateStruct(
        name, 2, dims, c_names.data(), static_cast<unsigned>(c_names.size())
    ));
    if (!s) {
        throw std::runtime_error("Failed to create MAT struct");
    }

    for (size_t i = 0; i < field_names.size(); ++i) {
        MatVarPtr child = pyobject_to_matvar(field_names[i].c_str(), field_values[i], opts);
        Mat_VarSetStructFieldByIndex(s.get(), i, 0, child.get());
        child.release();
    }
    return s;
}

MatVarPtr structured_ndarray_to_matvar(const char* name, nb::object arr_obj, const SaveOptions& opts) {
    if (opts.mat_version == MAT_FT_MAT4) {
        throw nb::value_error("MAT4 format does not support MATLAB structs (structured ndarray)");
    }

    nb::object dtype = arr_obj.attr("dtype");
    nb::tuple names_tuple = nb::cast<nb::tuple>(dtype.attr("names"));

    std::vector<std::string> field_names;
    field_names.reserve(names_tuple.size());
    for (nb::handle fn_h : names_tuple) {
        std::string fname = nb::cast<std::string>(fn_h);
        if (!check_matlab_name(fname, opts, /*is_field=*/true)) {
            continue;
        }
        field_names.push_back(std::move(fname));
    }

    std::vector<size_t> dims = normalize_matlab_dims(extract_shape(arr_obj), opts);
    size_t total_elements = 1;
    for (size_t d : dims) {
        total_elements *= d;
    }

    if (field_names.empty()) {
        MatVarPtr s(Mat_VarCreateStruct(name, static_cast<int>(dims.size()), dims.data(), nullptr, 0));
        if (!s) {
            throw std::runtime_error("Failed to create empty structured MAT struct");
        }
        return s;
    }

    std::vector<const char*> c_names;
    c_names.reserve(field_names.size());
    for (const auto& fn : field_names) {
        c_names.push_back(fn.c_str());
    }

    MatVarPtr s(Mat_VarCreateStruct(
        name,
        static_cast<int>(dims.size()),
        dims.data(),
        c_names.data(),
        static_cast<unsigned>(c_names.size())
    ));
    if (!s) {
        throw std::runtime_error("Failed to create structured MAT struct array");
    }

    nb::object flat = arr_obj.attr("ravel")("F");
    for (size_t elem_idx = 0; elem_idx < total_elements; ++elem_idx) {
        nb::object elem = flat.attr("__getitem__")(elem_idx);
        for (size_t field_idx = 0; field_idx < field_names.size(); ++field_idx) {
            nb::object field_val = elem.attr("__getitem__")(nb::str(field_names[field_idx].c_str()));
            MatVarPtr child = pyobject_to_matvar(field_names[field_idx].c_str(), field_val, opts);
            Mat_VarSetStructFieldByIndex(s.get(), field_idx, elem_idx, child.get());
            child.release();
        }
    }
    return s;
}

MatVarPtr object_ndarray_to_cell(const char* name, nb::object arr_obj, const SaveOptions& opts) {
    if (opts.mat_version == MAT_FT_MAT4) {
        throw nb::value_error("MAT4 format does not support cell arrays");
    }

    std::vector<size_t> dims = normalize_matlab_dims(extract_shape(arr_obj), opts);
    size_t total_elements = 1;
    for (size_t d : dims) {
        total_elements *= d;
    }

    MatVarPtr cell(Mat_VarCreate(
        name, MAT_C_CELL, MAT_T_CELL, static_cast<int>(dims.size()), dims.data(), nullptr, 0
    ));
    if (!cell) {
        throw std::runtime_error("Failed to create MAT cell array");
    }

    nb::object flat = arr_obj.attr("ravel")("F");
    for (size_t i = 0; i < total_elements; ++i) {
        nb::object item = flat.attr("__getitem__")(i);
        MatVarPtr child = pyobject_to_matvar("", item, opts);
        Mat_VarSetCell(cell.get(), static_cast<int>(i), child.get());
        child.release();
    }
    return cell;
}

MatVarPtr sequence_to_matvar(const char* name, nb::handle seq_obj, const SaveOptions& opts) {
    size_t n = nb::len(seq_obj);
    if (n == 0) {
        return create_empty_double(name);
    }

    // Check if any element is a dict/mapping or None; those should be stored as a cell array.
    bool force_cell = false;
    for (nb::handle item : seq_obj) {
        if (item.is_none() || nb::isinstance<nb::dict>(item)) {
            force_cell = true;
            break;
        }
    }

    auto np = nb::module_::import_("numpy");
    if (!force_cell) {
        try {
            nb::object arr = np.attr("asarray")(seq_obj);
            nb::object dtype = arr.attr("dtype");
            std::string kind = nb::cast<std::string>(dtype.attr("kind"));
            if (kind != "O" && dtype.attr("fields").is_none()) {
                return pyobject_to_matvar(name, arr, opts);
            }
        } catch (const nb::python_error&) {
            // Ragged or heterogeneous sequence -> fall through to cell array
        }
    }

    if (opts.mat_version == MAT_FT_MAT4) {
        throw nb::value_error("MAT4 format does not support heterogeneous sequences (cell arrays)");
    }

    std::vector<size_t> dims = normalize_matlab_dims({n}, opts);
    MatVarPtr cell(Mat_VarCreate(
        name, MAT_C_CELL, MAT_T_CELL, static_cast<int>(dims.size()), dims.data(), nullptr, 0
    ));
    if (!cell) {
        throw std::runtime_error("Failed to create MAT cell array from sequence");
    }

    size_t i = 0;
    for (nb::handle item : seq_obj) {
        MatVarPtr child = pyobject_to_matvar("", item, opts);
        Mat_VarSetCell(cell.get(), static_cast<int>(i), child.get());
        child.release();
        ++i;
    }
    return cell;
}

MatVarPtr ndarray_to_matvar(const char* name, nb::object arr_obj, const SaveOptions& opts) {
    auto np = nb::module_::import_("numpy");
    nb::object dtype = arr_obj.attr("dtype");

    if (!dtype.attr("fields").is_none()) {
        return structured_ndarray_to_matvar(name, std::move(arr_obj), opts);
    }

    std::string kind = nb::cast<std::string>(dtype.attr("kind"));
    size_t itemsize = nb::cast<size_t>(dtype.attr("itemsize"));

    if (kind == "O") {
        return object_ndarray_to_cell(name, std::move(arr_obj), opts);
    }

    if (kind == "U" || kind == "S") {
        nb::object flat = arr_obj.attr("ravel")("F");
        size_t n = nb::len(flat);
        if (n == 0) {
            return create_char_rows(name, {}, opts);
        }
        std::vector<std::string> rows;
        rows.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            nb::object item = flat.attr("__getitem__")(i);
            if (kind == "S") {
                nb::bytes b = nb::cast<nb::bytes>(item.attr("tobytes")());
                std::string_view sv(b.c_str(), b.size());
                while (!sv.empty() && sv.back() == '\0') {
                    sv.remove_suffix(1);
                }
                rows.push_back(latin1_to_utf8(sv));
            } else {
                rows.push_back(nb::cast<std::string>(nb::str(item)));
            }
        }
        return create_char_rows(name, rows, opts);
    }

    nb::object native_dtype = dtype.attr("newbyteorder")("=");
    nb::object f_arr = np.attr("asfortranarray")(arr_obj, nb::arg("dtype") = native_dtype);

    std::vector<size_t> dims = normalize_matlab_dims(extract_shape(f_arr), opts);

    size_t num_elements = 1;
    for (size_t d : dims) {
        num_elements *= d;
    }

    if (kind == "b") {
        if (opts.mat_version == MAT_FT_MAT4) {
            f_arr = np.attr("asfortranarray")(f_arr, nb::arg("dtype") = np.attr("float64"));
            kind = "f";
            itemsize = 8;
        } else {
            auto view = nb::cast<nb::ndarray<const bool, nb::f_contig, nb::device::cpu>>(f_arr);
            std::vector<uint8_t> buf(num_elements);
            const bool* src = view.data();
            for (size_t i = 0; i < num_elements; ++i) {
                buf[i] = src[i] ? 1 : 0;
            }
            void* data_ptr = num_elements > 0 ? buf.data() : nullptr;
            MatVarPtr var(Mat_VarCreate(
                name, MAT_C_UINT8, MAT_T_UINT8, static_cast<int>(dims.size()), dims.data(), data_ptr, MAT_F_LOGICAL
            ));
            if (!var) {
                throw std::runtime_error("Failed to create logical MAT variable");
            }
            return var;
        }
    }

    if (kind == "c") {
        if (itemsize == 16) {
            auto view = nb::cast<nb::ndarray<const std::complex<double>, nb::f_contig, nb::device::cpu>>(f_arr);
            return create_complex_matvar<double>(
                name, MAT_C_DOUBLE, MAT_T_DOUBLE, dims, view.data(), num_elements
            );
        }
        if (itemsize == 8) {
            if (opts.mat_version == MAT_FT_MAT4) {
                f_arr = np.attr("asfortranarray")(f_arr, nb::arg("dtype") = np.attr("complex128"));
                auto view = nb::cast<nb::ndarray<const std::complex<double>, nb::f_contig, nb::device::cpu>>(f_arr);
                return create_complex_matvar<double>(
                    name, MAT_C_DOUBLE, MAT_T_DOUBLE, dims, view.data(), num_elements
                );
            }
            auto view = nb::cast<nb::ndarray<const std::complex<float>, nb::f_contig, nb::device::cpu>>(f_arr);
            return create_complex_matvar<float>(
                name, MAT_C_SINGLE, MAT_T_SINGLE, dims, view.data(), num_elements
            );
        }
        throw nb::type_error(format_str("Unsupported complex itemsize: {}", itemsize).c_str());
    }

    matio_classes cls = MAT_C_EMPTY;
    matio_types mtype = MAT_T_UNKNOWN;

    if (kind == "f") {
        if (itemsize == 8) {
            cls = MAT_C_DOUBLE;
            mtype = MAT_T_DOUBLE;
        } else if (itemsize == 4) {
            cls = MAT_C_SINGLE;
            mtype = MAT_T_SINGLE;
        } else if (itemsize == 2) {
            f_arr = np.attr("asfortranarray")(f_arr, nb::arg("dtype") = np.attr("float32"));
            cls = MAT_C_SINGLE;
            mtype = MAT_T_SINGLE;
        } else {
            throw nb::type_error(format_str("Unsupported float itemsize: {}", itemsize).c_str());
        }
    } else if (kind == "i") {
        if (itemsize == 1) {
            cls = MAT_C_INT8;
            mtype = MAT_T_INT8;
        } else if (itemsize == 2) {
            cls = MAT_C_INT16;
            mtype = MAT_T_INT16;
        } else if (itemsize == 4) {
            cls = MAT_C_INT32;
            mtype = MAT_T_INT32;
        } else if (itemsize == 8) {
            if (opts.mat_version == MAT_FT_MAT4) {
                f_arr = np.attr("asfortranarray")(f_arr, nb::arg("dtype") = np.attr("float64"));
                cls = MAT_C_DOUBLE;
                mtype = MAT_T_DOUBLE;
            } else {
                cls = MAT_C_INT64;
                mtype = MAT_T_INT64;
            }
        } else {
            throw nb::type_error(format_str("Unsupported signed int itemsize: {}", itemsize).c_str());
        }
    } else if (kind == "u") {
        if (itemsize == 1) {
            cls = MAT_C_UINT8;
            mtype = MAT_T_UINT8;
        } else if (itemsize == 2) {
            cls = MAT_C_UINT16;
            mtype = MAT_T_UINT16;
        } else if (itemsize == 4) {
            cls = MAT_C_UINT32;
            mtype = MAT_T_UINT32;
        } else if (itemsize == 8) {
            if (opts.mat_version == MAT_FT_MAT4) {
                f_arr = np.attr("asfortranarray")(f_arr, nb::arg("dtype") = np.attr("float64"));
                cls = MAT_C_DOUBLE;
                mtype = MAT_T_DOUBLE;
            } else {
                cls = MAT_C_UINT64;
                mtype = MAT_T_UINT64;
            }
        } else {
            throw nb::type_error(format_str("Unsupported unsigned int itemsize: {}", itemsize).c_str());
        }
    } else {
        throw nb::type_error(format_str("Unsupported numpy dtype kind: '{}'", kind).c_str());
    }

    auto view = nb::cast<nb::ndarray<nb::ro, nb::f_contig, nb::device::cpu>>(f_arr);
    void* data_ptr = num_elements > 0 ? const_cast<void*>(view.data()) : nullptr;
    MatVarPtr var(Mat_VarCreate(
        name, cls, mtype, static_cast<int>(dims.size()), dims.data(), data_ptr, 0
    ));
    if (!var) {
        throw std::runtime_error(format_str("Failed to create MAT variable '{}'", name ? name : ""));
    }
    return var;
}

MatVarPtr pyobject_to_matvar(const char* name, nb::handle obj, const SaveOptions& opts) {
    if (obj.is_none()) {
        return create_empty_double(name);
    }

    if (nb::isinstance<nb::bool_>(obj)) {
        bool v = nb::cast<bool>(obj);
        size_t dims[2] = {1, 1};
        if (opts.mat_version == MAT_FT_MAT4) {
            double dv = v ? 1.0 : 0.0;
            MatVarPtr var(Mat_VarCreate(name, MAT_C_DOUBLE, MAT_T_DOUBLE, 2, dims, &dv, 0));
            if (!var) {
                throw std::runtime_error("Failed to create MAT4 logical scalar");
            }
            return var;
        }
        uint8_t uv = v ? 1 : 0;
        MatVarPtr var(Mat_VarCreate(name, MAT_C_UINT8, MAT_T_UINT8, 2, dims, &uv, MAT_F_LOGICAL));
        if (!var) {
            throw std::runtime_error("Failed to create MAT logical scalar");
        }
        return var;
    }

    if (nb::isinstance<nb::int_>(obj)) {
        size_t dims[2] = {1, 1};
        if (opts.mat_version == MAT_FT_MAT4) {
            double dv = nb::cast<double>(obj);
            MatVarPtr var(Mat_VarCreate(name, MAT_C_DOUBLE, MAT_T_DOUBLE, 2, dims, &dv, 0));
            if (!var) {
                throw std::runtime_error("Failed to create MAT4 int scalar");
            }
            return var;
        }
        try {
            int64_t v = nb::cast<int64_t>(obj);
            MatVarPtr var(Mat_VarCreate(name, MAT_C_INT64, MAT_T_INT64, 2, dims, &v, 0));
            if (!var) {
                throw std::runtime_error("Failed to create MAT int64 scalar");
            }
            return var;
        } catch (const nb::cast_error&) {
            uint64_t v = nb::cast<uint64_t>(obj);
            MatVarPtr var(Mat_VarCreate(name, MAT_C_UINT64, MAT_T_UINT64, 2, dims, &v, 0));
            if (!var) {
                throw std::runtime_error("Failed to create MAT uint64 scalar");
            }
            return var;
        }
    }

    if (nb::isinstance<nb::float_>(obj)) {
        double v = nb::cast<double>(obj);
        size_t dims[2] = {1, 1};
        MatVarPtr var(Mat_VarCreate(name, MAT_C_DOUBLE, MAT_T_DOUBLE, 2, dims, &v, 0));
        if (!var) {
            throw std::runtime_error("Failed to create MAT double scalar");
        }
        return var;
    }

    if (PyComplex_Check(obj.ptr())) {
        std::complex<double> v(PyComplex_RealAsDouble(obj.ptr()), PyComplex_ImagAsDouble(obj.ptr()));
        return create_complex_matvar<double>(name, MAT_C_DOUBLE, MAT_T_DOUBLE, {1, 1}, &v, 1);
    }

    if (nb::isinstance<nb::str>(obj)) {
        std::string s = nb::cast<std::string>(obj);
        if (s.empty()) {
            return create_char_rows(name, {}, opts);
        }
        return create_char_rows(name, {s}, opts);
    }

    if (nb::isinstance<nb::bytes>(obj)) {
        nb::bytes b = nb::borrow<nb::bytes>(obj);
        std::string s = latin1_to_utf8(std::string_view(b.c_str(), b.size()));
        if (s.empty()) {
            return create_char_rows(name, {}, opts);
        }
        return create_char_rows(name, {s}, opts);
    }

    if (nb::isinstance<nb::dict>(obj)) {
        return dict_to_matvar(name, obj, opts);
    }

    if (nb::isinstance<nb::list>(obj) || nb::isinstance<nb::tuple>(obj)) {
        return sequence_to_matvar(name, obj, opts);
    }

    auto np = nb::module_::import_("numpy");
    nb::object ndarray_type = np.attr("ndarray");
    nb::object generic_type = np.attr("generic");

    if (nb::isinstance(obj, generic_type)) {
        return ndarray_to_matvar(name, np.attr("asarray")(obj), opts);
    }

    if (nb::isinstance(obj, ndarray_type)) {
        return ndarray_to_matvar(name, nb::borrow<nb::object>(obj), opts);
    }

    if (nb::hasattr(obj, "__array__")) {
        return ndarray_to_matvar(name, np.attr("asarray")(obj), opts);
    }

    throw nb::type_error(
        format_str("Unsupported type for savemat variable '{}': {}",
                    name ? name : "<unnamed>",
                    nb::cast<std::string>(nb::str(obj.type()))).c_str()
    );
}

}  // namespace

void savemat(
    const std::filesystem::path& filename,
    const nb::object& mdict,
    bool appendmat,
    const std::string& format,
    bool long_field_names,
    bool do_compression,
    const std::string& oned_as,
    std::optional<std::string> header
) {
    if (!nb::hasattr(mdict, "items")) {
        throw nb::type_error("mdict must be a mapping with an items() method");
    }

    SaveOptions opts = parse_save_options(format, long_field_names, do_compression, oned_as);

    std::string filename_str = filename.string();
    if (appendmat) {
        if (filename_str.size() < 4 || filename_str.compare(filename_str.size() - 4, 4, ".mat") != 0) {
            filename_str += ".mat";
        }
    }

    const char* hdr_ptr = header.has_value() ? header->c_str() : nullptr;
    const bool lock_hdf5 = (opts.mat_version == MAT_FT_MAT73);

    MatFilePtr matfp;
    {
        nb::gil_scoped_release release;
        std::unique_lock<std::mutex> h5_lock(pymatio::hdf5_mutex(), std::defer_lock);
        if (lock_hdf5) {
            h5_lock.lock();
        }
        matfp.reset(Mat_CreateVer(filename_str.c_str(), hdr_ptr, opts.mat_version));
    }
    if (!matfp) {
        throw std::runtime_error("Failed to create MAT file: " + filename_str);
    }

    auto close_matfp = [&]() {
        if (!matfp) {
            return;
        }
        nb::gil_scoped_release release;
        std::unique_lock<std::mutex> h5_lock(pymatio::hdf5_mutex(), std::defer_lock);
        if (lock_hdf5) {
            h5_lock.lock();
        }
        matfp.reset();
    };
    struct MatCloseGuard {
        decltype(close_matfp)& fn;
        ~MatCloseGuard() { fn(); }
    } close_guard{close_matfp};

    nb::object items = mdict.attr("items")();
    for (nb::handle pair_h : items) {
        nb::tuple pair = nb::cast<nb::tuple>(pair_h);
        nb::handle key_h = pair[0];
        nb::handle val_h = pair[1];
        if (!nb::isinstance<nb::str>(key_h)) {
            warn_skipped_name("Skipping non-string top-level key in mdict");
            continue;
        }
        std::string name = nb::cast<std::string>(key_h);
        if (!check_matlab_name(name, opts, /*is_field=*/false)) {
            continue;
        }
        MatVarPtr matvar = pyobject_to_matvar(name.c_str(), val_h, opts);
        if (!matvar) {
            throw std::runtime_error(format_str("Failed to convert variable '{}' to matvar", name));
        }
        int err = 0;
        {
            nb::gil_scoped_release release;
            std::unique_lock<std::mutex> h5_lock(pymatio::hdf5_mutex(), std::defer_lock);
            if (lock_hdf5) {
                h5_lock.lock();
            }
            err = Mat_VarWrite(matfp.get(), matvar.get(), opts.compression);
        }
    if (err != 0) {
        throw std::runtime_error(
            format_str("Mat_VarWrite failed for variable '{}' (error code {})", name, err)
        );
    }
    }
}

void create_empty_mat(const std::string& filename, const std::string& format) {
    SaveOptions opts = parse_save_options(format, /*long_field_names=*/false, /*do_compression=*/false, "row");
    const bool lock_hdf5 = (opts.mat_version == MAT_FT_MAT73);

    nb::gil_scoped_release release;
    std::unique_lock<std::mutex> h5_lock(pymatio::hdf5_mutex(), std::defer_lock);
    if (lock_hdf5) {
        h5_lock.lock();
    }
    MatFilePtr matfp(Mat_CreateVer(filename.c_str(), nullptr, opts.mat_version));
    if (!matfp) {
        throw std::runtime_error("Failed to create MAT file: " + filename);
    }
}

void write_var_to_mat(
    const std::string& filename,
    const std::string& var_name,
    nb::handle value,
    bool do_compression,
    const std::string& oned_as
) {
    const bool maybe_mat73 = pymatio::is_mat73_file(filename);
    MatFilePtr matfp;
    mat_ft detected_version = MAT_FT_MAT5;
    {
        nb::gil_scoped_release release;
        std::unique_lock<std::mutex> h5_lock(pymatio::hdf5_mutex(), std::defer_lock);
        if (maybe_mat73) {
            h5_lock.lock();
        }
        matfp.reset(Mat_Open(filename.c_str(), MAT_ACC_RDWR));
        if (!matfp) {
            throw std::runtime_error("Failed to open MAT file for writing: " + filename);
        }
        detected_version = Mat_GetVersion(matfp.get());
    }

    const bool lock_hdf5 = (detected_version == MAT_FT_MAT73);
    auto close_matfp = [&]() {
        if (!matfp) {
            return;
        }
        nb::gil_scoped_release release;
        std::unique_lock<std::mutex> h5_lock(pymatio::hdf5_mutex(), std::defer_lock);
        if (lock_hdf5) {
            h5_lock.lock();
        }
        matfp.reset();
    };
    struct MatCloseGuard {
        decltype(close_matfp)& fn;
        ~MatCloseGuard() { fn(); }
    } close_guard{close_matfp};

    std::string fmt = "5";
    if (detected_version == MAT_FT_MAT4) {
        fmt = "4";
    } else if (detected_version == MAT_FT_MAT73) {
        fmt = "7.3";
    }
    SaveOptions opts = parse_save_options(
        fmt, /*long_field_names=*/(detected_version != MAT_FT_MAT4), do_compression, oned_as
    );
    if (!check_matlab_name(var_name, opts, /*is_field=*/false)) {
        throw nb::value_error(format_str("Invalid MATLAB variable name: '{}'", var_name).c_str());
    }

    MatVarPtr matvar = pyobject_to_matvar(var_name.c_str(), value, opts);
    if (!matvar) {
        throw std::runtime_error(format_str("Failed to convert variable '{}' to matvar", var_name));
    }

    int err = 0;
    {
        nb::gil_scoped_release release;
        std::unique_lock<std::mutex> h5_lock(pymatio::hdf5_mutex(), std::defer_lock);
        if (lock_hdf5) {
            h5_lock.lock();
        }
        // Delete existing variable with same name if present (ignore if missing)
        Mat_VarDelete(matfp.get(), var_name.c_str());
        err = Mat_VarWrite(matfp.get(), matvar.get(), opts.compression);
    }
    if (err != 0) {
        throw std::runtime_error(
            format_str("Mat_VarWrite failed for variable '{}' (error code {})", var_name, err)
        );
    }
}

bool delete_var_from_mat(const std::string& filename, const std::string& var_name) {
    const bool maybe_mat73 = pymatio::is_mat73_file(filename);
    nb::gil_scoped_release release;
    std::unique_lock<std::mutex> h5_lock(pymatio::hdf5_mutex(), std::defer_lock);
    if (maybe_mat73) {
        h5_lock.lock();
    }
    MatFilePtr matfp(Mat_Open(filename.c_str(), MAT_ACC_RDWR));
    if (!matfp) {
        throw std::runtime_error("Failed to open MAT file for editing: " + filename);
    }
    if (!maybe_mat73 && Mat_GetVersion(matfp.get()) == MAT_FT_MAT73) {
        h5_lock.lock();
    }
    int err = Mat_VarDelete(matfp.get(), var_name.c_str());
    return err == 0;
}

}  // namespace pymatio
