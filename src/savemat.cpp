#include "savemat.h"

#include <nanobind/ndarray.h>
#include <nanobind/stl/complex.h>
#include <nanobind/stl/filesystem.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/vector.h>

#include <matio.h>
#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <complex>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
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
            fmt::format("Unsupported MAT format '{}': expected '5', '7.3', or '4'", format).c_str()
        );
    }

    if (oned_as == "row") {
        opts.oned_as_column = false;
    } else if (oned_as == "column") {
        opts.oned_as_column = true;
    } else {
        throw nb::value_error(
            fmt::format("Invalid oned_as '{}': expected 'row' or 'column'", oned_as).c_str()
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
            fmt::format("Starting field name with a {} ({}) is not valid in MATLAB; skipping",
                        first == '_' ? "underscore" : "digit", name)
        );
    }
    if (is_field && name.size() > opts.max_name_len) {
        throw nb::value_error(
            fmt::format(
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

    // For MAT5 pure ASCII, MAT_T_UINT8 is compact and universally readable.
    // For MAT7.3 or any non-ASCII string, use UTF-16 (MAT_T_UINT16 for MAT7.3, MAT_T_UTF16 for MAT5).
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

MatVarPtr ndarray_to_matvar(const char* name, nb::object arr_obj, const SaveOptions& opts) {
    auto np = nb::module_::import_("numpy");
    nb::object dtype = arr_obj.attr("dtype");
    std::string kind = nb::cast<std::string>(dtype.attr("kind"));
    size_t itemsize = nb::cast<size_t>(dtype.attr("itemsize"));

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
                // Strip trailing null bytes from fixed-width S dtype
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

    // Ensure native byte order and Fortran-contiguous layout
    nb::object native_dtype = dtype.attr("newbyteorder")("=");
    nb::object f_arr = np.attr("asfortranarray")(arr_obj, nb::arg("dtype") = native_dtype);

    std::vector<size_t> raw_dims;
    nb::tuple shape_tuple = nb::cast<nb::tuple>(f_arr.attr("shape"));
    raw_dims.reserve(shape_tuple.size());
    for (nb::handle d : shape_tuple) {
        raw_dims.push_back(nb::cast<size_t>(d));
    }
    std::vector<size_t> dims = normalize_matlab_dims(raw_dims, opts);

    size_t num_elements = 1;
    for (size_t d : dims) {
        num_elements *= d;
    }

    if (kind == "b") {
        if (opts.mat_version == MAT_FT_MAT4) {
            // MAT4 has no logical flag; store as double (or uint8)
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
                // MAT4 complex is double precision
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
        throw nb::type_error(fmt::format("Unsupported complex itemsize: {}", itemsize).c_str());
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
            throw nb::type_error(fmt::format("Unsupported float itemsize: {}", itemsize).c_str());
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
            throw nb::type_error(fmt::format("Unsupported signed int itemsize: {}", itemsize).c_str());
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
            throw nb::type_error(fmt::format("Unsupported unsigned int itemsize: {}", itemsize).c_str());
        }
    } else {
        throw nb::type_error(fmt::format("Unsupported numpy dtype kind: '{}'", kind).c_str());
    }

    auto view = nb::cast<nb::ndarray<nb::ro, nb::f_contig, nb::device::cpu>>(f_arr);
    void* data_ptr = num_elements > 0 ? const_cast<void*>(view.data()) : nullptr;
    MatVarPtr var(Mat_VarCreate(
        name, cls, mtype, static_cast<int>(dims.size()), dims.data(), data_ptr, 0
    ));
    if (!var) {
        throw std::runtime_error(fmt::format("Failed to create MAT variable '{}'", name ? name : ""));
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

    auto np = nb::module_::import_("numpy");
    nb::object ndarray_type = np.attr("ndarray");
    nb::object generic_type = np.attr("generic");

    if (nb::isinstance(obj, generic_type)) {
        return ndarray_to_matvar(name, np.attr("asarray")(obj), opts);
    }

    if (nb::isinstance(obj, ndarray_type)) {
        return ndarray_to_matvar(name, nb::borrow<nb::object>(obj), opts);
    }

    throw nb::type_error(
        fmt::format("Unsupported type for savemat variable '{}': {}",
                    name ? name : "<unnamed>",
                    nb::cast<std::string>(nb::str(obj.type()))).c_str()
    );
}

}  // namespace

void savemat(
    const std::filesystem::path& filename,
    const nb::dict& mdict,
    bool appendmat,
    const std::string& format,
    bool long_field_names,
    bool do_compression,
    const std::string& oned_as,
    std::optional<std::string> header
) {
    SaveOptions opts = parse_save_options(format, long_field_names, do_compression, oned_as);

    std::string filename_str = filename.string();
    if (appendmat) {
        if (filename_str.size() < 4 || filename_str.compare(filename_str.size() - 4, 4, ".mat") != 0) {
            filename_str += ".mat";
        }
    }

    const char* hdr_ptr = header.has_value() ? header->c_str() : nullptr;
    MatFilePtr matfp(Mat_CreateVer(filename_str.c_str(), hdr_ptr, opts.mat_version));
    if (!matfp) {
        throw std::runtime_error("Failed to create MAT file: " + filename_str);
    }

    for (auto [key_h, val_h] : mdict) {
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
            throw std::runtime_error(fmt::format("Failed to convert variable '{}' to matvar", name));
        }
        int err = Mat_VarWrite(matfp.get(), matvar.get(), opts.compression);
        if (err != 0) {
            throw std::runtime_error(
                fmt::format("Mat_VarWrite failed for variable '{}' (error code {})", name, err)
            );
        }
    }
}

}  // namespace pymatio
