#include <nanobind/nanobind.h>
#include <nanobind/ndarray.h>

#include <nanobind/stl/complex.h>
#include <nanobind/stl/filesystem.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/tuple.h>
#include <nanobind/stl/vector.h>

#include <matio.h>
#include <complex>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "lazy_hdf5.h"
#include "matio_private.h"
#include "matio_utils.h"
#include "savemat.h"

namespace nb = nanobind;
using pymatio::DebugLogger;
using pymatio::MatFilePtr;
using pymatio::MatVarPtr;

namespace {

nb::dict make_placeholder(const matvar_t* matvar, const char* reason) {
    nb::dict placeholder;
    placeholder["__matio_class_type__"] = nb::int_(static_cast<int>(matvar->class_type));
    placeholder["__matio_data_type__"] = nb::int_(static_cast<int>(matvar->data_type));
    placeholder["__matio_reason__"] = nb::str(reason);
    return placeholder;
}

struct LoadContext {
    bool simplify_cells = false;
    bool is_mat73 = false;
    const DebugLogger& logger;
    nb::object np_empty;
    nb::object np_object_dtype;

    nb::object make_empty_ndarray(const std::vector<ssize_t>& shape) {
        if (!np_empty.is_valid()) {
            auto np = nb::module_::import_("numpy");
            np_empty = np.attr("empty");
            np_object_dtype = np.attr("object_");
        }
        return np_empty(
            shape,
            nb::arg("dtype") = np_object_dtype,
            nb::arg("order") = "F"
        );
    }

    nb::object make_empty_ndarray() {
        std::vector<ssize_t> shape = {1, 1};
        return make_empty_ndarray(shape);
    }
};

bool is_unsupported_leaf(int class_type) {
    return class_type == MAT_C_OBJECT ||
           class_type == MAT_C_SPARSE ||
           class_type == MAT_C_OPAQUE ||
           class_type == MAT_C_FUNCTION;
}

std::string combine_var_type(const matvar_t* matvar) {
    static const char* data_type_desc[25] = {
        "Unknown",
        "8-bit, signed integer",
        "8-bit, unsigned integer",
        "16-bit, signed integer",
        "16-bit, unsigned integer",
        "32-bit, signed integer",
        "32-bit, unsigned integer",
        "IEEE 754 single-precision",
        "RESERVED",
        "IEEE 754 double-precision",
        "RESERVED",
        "RESERVED",
        "64-bit, signed integer",
        "64-bit, unsigned integer",
        "Matlab Array",
        "Compressed Data",
        "Unicode UTF-8 Encoded Character Data",
        "Unicode UTF-16 Encoded Character Data",
        "Unicode UTF-32 Encoded Character Data",
        "RESERVED",
        "String",
        "Cell Array",
        "Structure",
        "Array",
        "Function"
    };
    static const char* class_type_desc[18] = {
        "Undefined",
        "Cell Array",
        "Structure",
        "Object",
        "Character Array",
        "Sparse Array",
        "Double Precision Array",
        "Single Precision Array",
        "8-bit, signed integer array",
        "8-bit, unsigned integer array",
        "16-bit, signed integer array",
        "16-bit, unsigned integer array",
        "32-bit, signed integer array",
        "32-bit, unsigned integer array",
        "64-bit, signed integer array",
        "64-bit, unsigned integer array",
        "Function",
        "Opaque"
    };
    const char* cls = (matvar->class_type >= 0 && matvar->class_type < 18)
        ? class_type_desc[matvar->class_type]
        : "Unknown";
    const char* dt = (matvar->data_type >= 0 && matvar->data_type < 25)
        ? data_type_desc[matvar->data_type]
        : "Unknown";
    return std::string("class type: ") + cls + " | data type: " + dt;
}

void free_c_buffer(void* ptr) noexcept {
    std::free(ptr);
}

template <typename T>
void delete_array(void* ptr) noexcept {
    delete[] static_cast<T*>(ptr);
}

template <typename T>
nb::object make_f_contig_array(matvar_t* matvar, size_t num_elements, const std::vector<size_t>& shape) {
    if (!matvar->mem_conserve && matvar->data != nullptr && num_elements > 0) {
        auto* buf = static_cast<T*>(matvar->data);
        nb::capsule owner(buf, &free_c_buffer);
        matvar->data = nullptr;
        nb::ndarray<nb::numpy, nb::f_contig, T> arr(buf, shape.size(), shape.data(), owner);
        return arr.cast();
    }
    auto* buf = new T[num_elements];
    if (num_elements > 0 && matvar->data != nullptr) {
        std::memcpy(buf, matvar->data, num_elements * sizeof(T));
    }
    nb::capsule owner(buf, &delete_array<T>);
    nb::ndarray<nb::numpy, nb::f_contig, T> arr(buf, shape.size(), shape.data(), owner);
    return arr.cast();
}

nb::object make_f_contig_bool_array(matvar_t* matvar, size_t num_elements, const std::vector<size_t>& shape) {
    static_assert(sizeof(bool) == sizeof(uint8_t), "bool must be 1 byte");
    if (!matvar->mem_conserve && matvar->data != nullptr && num_elements > 0) {
        auto* raw = static_cast<uint8_t*>(matvar->data);
        for (size_t i = 0; i < num_elements; ++i) {
            raw[i] = raw[i] != 0 ? 1 : 0;
        }
        auto* buf = reinterpret_cast<bool*>(raw);
        nb::capsule owner(buf, &free_c_buffer);
        matvar->data = nullptr;
        nb::ndarray<nb::numpy, nb::f_contig, bool> arr(buf, shape.size(), shape.data(), owner);
        return arr.cast();
    }
    auto* buf = new bool[num_elements];
    auto* src = static_cast<const uint8_t*>(matvar->data);
    for (size_t i = 0; i < num_elements; ++i) {
        buf[i] = src[i] != 0;
    }
    nb::capsule owner(buf, &delete_array<bool>);
    nb::ndarray<nb::numpy, nb::f_contig, bool> arr(buf, shape.size(), shape.data(), owner);
    return arr.cast();
}

template <typename SrcScalar>
nb::object make_complex_scalar(const mat_complex_split_t* complex_split) {
    auto re = static_cast<const SrcScalar*>(complex_split->Re)[0];
    auto im = static_cast<const SrcScalar*>(complex_split->Im)[0];
    return nb::cast(std::complex<double>(static_cast<double>(re), static_cast<double>(im)));
}

template <typename DstScalar, typename SrcScalar>
nb::object make_f_contig_complex_array_from_split(
    const mat_complex_split_t* complex_split,
    size_t num_elements,
    const std::vector<size_t>& shape
) {
    auto* buf = new std::complex<DstScalar>[num_elements];
    auto* re = static_cast<const SrcScalar*>(complex_split->Re);
    auto* im = static_cast<const SrcScalar*>(complex_split->Im);
    for (size_t i = 0; i < num_elements; ++i) {
        buf[i] = std::complex<DstScalar>(static_cast<DstScalar>(re[i]), static_cast<DstScalar>(im[i]));
    }
    nb::capsule owner(buf, &delete_array<std::complex<DstScalar>>);
    nb::ndarray<nb::numpy, nb::f_contig, std::complex<DstScalar>> arr(buf, shape.size(), shape.data(), owner);
    return arr.cast();
}

std::vector<std::string> deduplicate_fieldnames(char* const* fieldnames, unsigned num_fields) {
    std::vector<std::string> unique_names;
    unique_names.reserve(num_fields);
    std::unordered_map<std::string, unsigned> seen_counts;
    for (unsigned i = 0; i < num_fields; ++i) {
        std::string base = fieldnames[i] ? std::string(fieldnames[i]) : std::string();
        unsigned& count = seen_counts[base];
        if (count == 0) {
            unique_names.push_back(base);
        } else {
            unique_names.push_back(pymatio::format_str("_{}_{}", count, base));
        }
        ++count;
    }
    return unique_names;
}

nb::object matvar_to_pyobject(
    matvar_t* matvar,
    int indent,
    LoadContext& ctx
);

nb::object handle_numeric(matvar_t* matvar, bool simplify_cells) {
    if (!matvar->data) {
        return nb::none();
    }

    size_t num_elements = 1;
    for (int i = 0; i < matvar->rank; ++i) {
        num_elements *= matvar->dims[i];
    }

    bool can_simplify = simplify_cells &&
                        (matvar->rank == 2) &&
                        (matvar->dims[0] == 1 || matvar->dims[1] == 1);

    auto compute_simplified_shape = [&]() -> std::vector<size_t> {
        std::vector<size_t> shape;
        shape.reserve(static_cast<size_t>(matvar->rank));

        for (int i = 0; i < matvar->rank; ++i) {
            if (matvar->dims[i] == 1 && can_simplify) {
                continue;
            }
            shape.push_back(static_cast<size_t>(matvar->dims[i]));
        }
        return shape;
    };

    if (matvar->isComplex) {
        auto* complex_split = static_cast<mat_complex_split_t*>(matvar->data);
        if (!complex_split || !complex_split->Re || !complex_split->Im) {
            throw std::runtime_error("Complex data is missing");
        }

        if (can_simplify && num_elements == 1) {
            switch (matvar->data_type) {
                case MAT_T_DOUBLE:
                    return make_complex_scalar<double>(complex_split);
                case MAT_T_SINGLE:
                    return make_complex_scalar<float>(complex_split);
                case MAT_T_INT8:
                    return make_complex_scalar<int8_t>(complex_split);
                case MAT_T_UINT8:
                    return make_complex_scalar<uint8_t>(complex_split);
                case MAT_T_INT16:
                    return make_complex_scalar<int16_t>(complex_split);
                case MAT_T_UINT16:
                    return make_complex_scalar<uint16_t>(complex_split);
                case MAT_T_INT32:
                    return make_complex_scalar<int32_t>(complex_split);
                case MAT_T_UINT32:
                    return make_complex_scalar<uint32_t>(complex_split);
                case MAT_T_INT64:
                    return make_complex_scalar<int64_t>(complex_split);
                case MAT_T_UINT64:
                    return make_complex_scalar<uint64_t>(complex_split);
                default:
                    throw std::runtime_error("Unsupported MAT data type: " + std::to_string(matvar->data_type));
            }
        }

        std::vector<size_t> shape = compute_simplified_shape();

        switch (matvar->data_type) {
            case MAT_T_DOUBLE:
                return make_f_contig_complex_array_from_split<double, double>(complex_split, num_elements, shape);
            case MAT_T_SINGLE:
                return make_f_contig_complex_array_from_split<float, float>(complex_split, num_elements, shape);
            case MAT_T_INT8:
                return make_f_contig_complex_array_from_split<double, int8_t>(complex_split, num_elements, shape);
            case MAT_T_UINT8:
                return make_f_contig_complex_array_from_split<double, uint8_t>(complex_split, num_elements, shape);
            case MAT_T_INT16:
                return make_f_contig_complex_array_from_split<double, int16_t>(complex_split, num_elements, shape);
            case MAT_T_UINT16:
                return make_f_contig_complex_array_from_split<double, uint16_t>(complex_split, num_elements, shape);
            case MAT_T_INT32:
                return make_f_contig_complex_array_from_split<double, int32_t>(complex_split, num_elements, shape);
            case MAT_T_UINT32:
                return make_f_contig_complex_array_from_split<double, uint32_t>(complex_split, num_elements, shape);
            case MAT_T_INT64:
                return make_f_contig_complex_array_from_split<double, int64_t>(complex_split, num_elements, shape);
            case MAT_T_UINT64:
                return make_f_contig_complex_array_from_split<double, uint64_t>(complex_split, num_elements, shape);
            default:
                throw std::runtime_error("Unsupported MAT data type: " + std::to_string(matvar->data_type));
        }
    }

    if (can_simplify && num_elements == 1) {
        switch (matvar->data_type) {
            case MAT_T_DOUBLE:
                return nb::cast(static_cast<double*>(matvar->data)[0]);
            case MAT_T_SINGLE:
                return nb::cast(static_cast<float*>(matvar->data)[0]);
            case MAT_T_INT8:
                return nb::cast(static_cast<int8_t*>(matvar->data)[0]);
            case MAT_T_INT16:
                return nb::cast(static_cast<int16_t*>(matvar->data)[0]);
            case MAT_T_INT32:
                return nb::cast(static_cast<int32_t*>(matvar->data)[0]);
            case MAT_T_INT64:
                return nb::cast(static_cast<int64_t*>(matvar->data)[0]);
            case MAT_T_UINT8:
                if (matvar->isLogical) {
                    return nb::cast(static_cast<uint8_t*>(matvar->data)[0] != 0);
                }
                return nb::cast(static_cast<uint8_t*>(matvar->data)[0]);
            case MAT_T_UINT16:
                return nb::cast(static_cast<uint16_t*>(matvar->data)[0]);
            case MAT_T_UINT32:
                return nb::cast(static_cast<uint32_t*>(matvar->data)[0]);
            case MAT_T_UINT64:
                return nb::cast(static_cast<uint64_t*>(matvar->data)[0]);
            default:
                throw std::runtime_error("Unsupported MAT data type: " + std::to_string(matvar->data_type));
        }
    }

    std::vector<size_t> shape = compute_simplified_shape();

    switch (matvar->data_type) {
        case MAT_T_DOUBLE:
            return make_f_contig_array<double>(matvar, num_elements, shape);
        case MAT_T_SINGLE:
            return make_f_contig_array<float>(matvar, num_elements, shape);
        case MAT_T_INT8:
            return make_f_contig_array<int8_t>(matvar, num_elements, shape);
        case MAT_T_UINT8:
            if (matvar->isLogical) {
                return make_f_contig_bool_array(matvar, num_elements, shape);
            }
            return make_f_contig_array<uint8_t>(matvar, num_elements, shape);
        case MAT_T_INT16:
            return make_f_contig_array<int16_t>(matvar, num_elements, shape);
        case MAT_T_UINT16:
            return make_f_contig_array<uint16_t>(matvar, num_elements, shape);
        case MAT_T_INT32:
            return make_f_contig_array<int32_t>(matvar, num_elements, shape);
        case MAT_T_UINT32:
            return make_f_contig_array<uint32_t>(matvar, num_elements, shape);
        case MAT_T_INT64:
            return make_f_contig_array<int64_t>(matvar, num_elements, shape);
        case MAT_T_UINT64:
            return make_f_contig_array<uint64_t>(matvar, num_elements, shape);
        default:
            throw std::runtime_error("Unsupported MAT data type: " + std::to_string(matvar->data_type));
    }
}

nb::object matvar_to_numpy_cell(
    matvar_t* matvar,
    int indent,
    LoadContext& ctx
) {
    if (!matvar || matvar->class_type != MAT_C_CELL) {
        throw std::runtime_error("Invalid matvar or not a cell array");
    }

    std::vector<ssize_t> shape(matvar->dims, matvar->dims + matvar->rank);

    bool can_simplify = ctx.simplify_cells &&
                        (matvar->rank == 2) &&
                        (shape[0] == 1 || shape[1] == 1);

    if (can_simplify) {
        shape = {static_cast<ssize_t>(shape[0] * shape[1])};
    }

    size_t total_elements = 1;
    for (const auto& dim : shape) {
        total_elements *= static_cast<size_t>(dim);
    }
    ctx.logger.log_indent(indent, "cell total_elements: {:d}", total_elements);
    ctx.logger.log_indent(indent, "rank: {:d}", matvar->rank);

    if (total_elements == 1 && ctx.simplify_cells) {
        return matvar_to_pyobject(Mat_VarGetCell(matvar, 0), indent + 2, ctx);
    }

    nb::object cell_array = ctx.make_empty_ndarray(shape);

    matvar_t** cells = nullptr;
    if (matvar->data != nullptr && total_elements > 0) {
        cells = Mat_VarGetCellsLinear(matvar, 0, 1, total_elements);
    }
    auto cell_array_reshaped = cell_array.attr("ravel")("F");

    try {
        for (size_t i = 0; i < total_elements; ++i) {
            nb::object obj = nb::none();
            ctx.logger.log_indent(indent, "set item {:d}", i);

            if (cells != nullptr && cells[i]) {
                obj = matvar_to_pyobject(cells[i], indent + 2, ctx);
            }
            cell_array_reshaped.attr("__setitem__")(i, obj);
        }
    } catch (...) {
        if (cells != nullptr) {
            free(cells);
        }
        throw;
    }
    if (cells != nullptr) {
        free(cells);
    }
    return cell_array;
}

nb::object matvar_to_pyobject(
    matvar_t* matvar,
    int indent,
    LoadContext& ctx
) {
    if (matvar == nullptr) {
        return nb::none();
    }

    ctx.logger.log_indent(indent, "matvar {:s}", combine_var_type(matvar));

    switch (matvar->class_type) {
        case MAT_C_DOUBLE:
        case MAT_C_SINGLE:
        case MAT_C_INT8:
        case MAT_C_UINT8:
        case MAT_C_INT16:
        case MAT_C_UINT16:
        case MAT_C_INT32:
        case MAT_C_UINT32:
        case MAT_C_INT64:
        case MAT_C_UINT64:
            return handle_numeric(matvar, ctx.simplify_cells);
        case MAT_C_EMPTY:
            return nb::none();
        case MAT_C_STRUCT: {
            if (!matvar->internal) {
                const char* name = matvar->name ? matvar->name : "<unnamed>";
                throw std::runtime_error("Malformed MAT_C_STRUCT variable: " + std::string(name));
            }
            if (!matvar->data || !matvar->internal->fieldnames) {
                if (ctx.simplify_cells) {
                    return nb::dict();
                }
                return ctx.make_empty_ndarray();
            }

            size_t total_elements = 1;
            for (int i = 0; i < matvar->rank; ++i) {
                total_elements *= matvar->dims[i];
            }

            const auto field_names = deduplicate_fieldnames(
                matvar->internal->fieldnames, matvar->internal->num_fields
            );

            if (!ctx.simplify_cells && matvar->internal->num_fields > 0 && total_elements > 0) {
                for (unsigned field_index = 0; field_index < matvar->internal->num_fields; ++field_index) {
                    for (size_t struct_index = 0; struct_index < total_elements; ++struct_index) {
                        matvar_t* field_var = Mat_VarGetStructFieldByIndex(matvar, field_index, struct_index);
                        if (field_var != nullptr && is_unsupported_leaf(field_var->class_type)) {
                            return make_placeholder(
                                matvar, "Struct contains unsupported leaf types; returning placeholder"
                            );
                        }
                    }
                }
            }

            bool is_vector_struct_array =
                (matvar->rank == 2) && (matvar->dims[0] == 1 || matvar->dims[1] == 1);
            if (ctx.is_mat73 && !ctx.simplify_cells && total_elements > 1 && is_vector_struct_array) {
                nb::dict struct_dict;
                ctx.logger.log_indent(indent, "matvar->internal->num_fields: {:d}", matvar->internal->num_fields);
                for (unsigned field_index = 0; field_index < matvar->internal->num_fields; ++field_index) {
                    const std::string& field_name = field_names[field_index];
                    ctx.logger.log_indent(indent, "field_name: {:s}", field_name);

                    nb::list field_values;
                    for (size_t struct_index = 0; struct_index < total_elements; ++struct_index) {
                        matvar_t* field_var = Mat_VarGetStructFieldByIndex(matvar, field_index, struct_index);
                        if (field_var) {
                            field_values.append(
                                matvar_to_pyobject(field_var, indent + 2, ctx)
                            );
                        } else {
                            field_values.append(nb::none());
                        }
                    }
                    struct_dict[nb::str(field_name.c_str(), field_name.size())] = field_values;
                }
                return struct_dict;
            }

            auto make_struct_dict = [&](size_t struct_index) -> nb::dict {
                nb::dict struct_dict;
                ctx.logger.log_indent(indent, "matvar->internal->num_fields: {:d}", matvar->internal->num_fields);
                for (unsigned i = 0; i < matvar->internal->num_fields; ++i) {
                    const std::string& field_name = field_names[i];
                    matvar_t* field_var = Mat_VarGetStructFieldByIndex(matvar, i, struct_index);
                    ctx.logger.log_indent(indent, "field_name: {:s}", field_name);

                    nb::str key(field_name.c_str(), field_name.size());
                    if (field_var) {
                        struct_dict[key] =
                            matvar_to_pyobject(field_var, indent + 2, ctx);
                    } else {
                        struct_dict[key] = nb::none();
                    }
                }
                return struct_dict;
            };

            if (total_elements == 0) {
                if (ctx.simplify_cells) {
                    return nb::list();
                }
                std::vector<ssize_t> shape;
                shape.reserve(static_cast<size_t>(matvar->rank));
                for (int i = 0; i < matvar->rank; ++i) {
                    shape.push_back(static_cast<ssize_t>(matvar->dims[i]));
                }
                return ctx.make_empty_ndarray(shape);
            }

            if (total_elements == 1) {
                return make_struct_dict(0);
            }

            bool can_simplify = ctx.simplify_cells &&
                                (matvar->rank == 2) &&
                                (matvar->dims[0] == 1 || matvar->dims[1] == 1);
            if (can_simplify) {
                nb::list out;
                for (size_t i = 0; i < total_elements; ++i) {
                    out.append(make_struct_dict(i));
                }
                return out;
            }

            std::vector<ssize_t> shape;
            shape.reserve(static_cast<size_t>(matvar->rank));
            for (int i = 0; i < matvar->rank; ++i) {
                shape.push_back(static_cast<ssize_t>(matvar->dims[i]));
            }

            nb::object struct_array = ctx.make_empty_ndarray(shape);
            nb::object struct_array_reshaped = struct_array.attr("ravel")("F");
            for (size_t i = 0; i < total_elements; ++i) {
                struct_array_reshaped.attr("__setitem__")(i, make_struct_dict(i));
            }
            return struct_array;
        }
        case MAT_C_CELL:
            return matvar_to_numpy_cell(matvar, indent, ctx);
        case MAT_C_CHAR: {
            if (!matvar->data || matvar->nbytes == 0) {
                return nb::str("");
            }

            auto decode_row = [&](std::string_view raw_str) -> nb::object {
                std::string utf8_str = pymatio::string_to_utf8(matvar->data_type, raw_str);
                ctx.logger.log_indent(indent + 2, "MAT_C_CHAR matvar->data: `{:s}`", utf8_str);
                return nb::str(utf8_str.data(), utf8_str.size());
            };

            if (matvar->rank == 2 && matvar->dims != nullptr && matvar->dims[0] > 1 && matvar->dims[1] >= 1) {
                size_t rows = matvar->dims[0];
                size_t cols = matvar->dims[1];
                size_t elem_size = static_cast<size_t>(matvar->data_size);
                const char* base = static_cast<const char*>(matvar->data);

                nb::list out;
                for (size_t row = 0; row < rows; ++row) {
                    std::string row_bytes;
                    row_bytes.reserve(cols * elem_size);
                    for (size_t col = 0; col < cols; ++col) {
                        size_t offset = (row + col * rows) * elem_size;
                        row_bytes.append(base + offset, elem_size);
                    }
                    out.append(decode_row(row_bytes));
                }
                return out;
            }
            std::string_view raw_str(static_cast<const char*>(matvar->data), matvar->nbytes);
            return decode_row(raw_str);
        }
        case MAT_C_OBJECT:
            return make_placeholder(matvar, "MATLAB object is not decoded; returning placeholder");
        case MAT_C_SPARSE:
            return make_placeholder(matvar, "Sparse matrix is not decoded; returning placeholder");
        case MAT_C_OPAQUE:
            return make_placeholder(matvar, "Opaque MATLAB type is not decoded; returning placeholder");
        case MAT_C_FUNCTION:
            return make_placeholder(matvar, "MATLAB function is not decoded; returning placeholder");
        default:
            throw std::runtime_error("Unsupported MAT class: " + std::to_string(matvar->class_type));
    }
}

std::optional<std::vector<std::string>> parse_variable_names(const nb::object& variable_names_obj) {
    if (variable_names_obj.is_none()) {
        return std::nullopt;
    }
    std::vector<std::string> names;
    if (nb::isinstance<nb::str>(variable_names_obj)) {
        names.push_back(nb::cast<std::string>(variable_names_obj));
        return names;
    }
    for (nb::handle item : variable_names_obj) {
        if (!nb::isinstance<nb::str>(item)) {
            throw nb::type_error("variable_names must be a str or an iterable of str");
        }
        names.push_back(nb::cast<std::string>(item));
    }
    return names;
}

nb::dict loadmat(
    const std::filesystem::path& filename,
    bool simplify_cells = false,
    bool debug_log_enabled = false,
    nb::object variable_names = nb::none()
) {
    DebugLogger logger(debug_log_enabled);
    const std::string filename_str = filename.string();
    logger.log("loadmat: {}", filename_str);

    if (!std::filesystem::exists(filename)) {
        PyErr_SetString(PyExc_FileNotFoundError, ("No such MAT file: " + filename_str).c_str());
        throw nb::python_error();
    }

    auto requested_names = parse_variable_names(variable_names);

    const bool needs_hdf5_lock = pymatio::is_mat73_file(filename_str);
    MatFilePtr matfp;
    {
        nb::gil_scoped_release release;
        std::unique_lock<std::mutex> h5_lock(pymatio::hdf5_mutex(), std::defer_lock);
        if (needs_hdf5_lock) {
            h5_lock.lock();
        }
        matfp.reset(Mat_Open(filename_str.c_str(), MAT_ACC_RDONLY));
    }
    if (!matfp) {
        throw std::runtime_error("Failed to open MAT file: " + filename_str);
    }

    const bool is_mat73 = (matfp->version == MAT_FT_MAT73);
    const bool lock_hdf5 = needs_hdf5_lock || is_mat73;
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

    auto free_matvar_locked = [&](MatVarPtr& v) {
        if (!v) {
            return;
        }
        if (lock_hdf5) {
            nb::gil_scoped_release release;
            std::lock_guard<std::mutex> h5_lock(pymatio::hdf5_mutex());
            v.reset();
        } else {
            v.reset();
        }
    };

    LoadContext ctx{simplify_cells, is_mat73, logger, {}, {}};
    nb::dict mat_dict;

    if (requested_names.has_value()) {
        std::unordered_set<std::string> seen;
        for (const std::string& req_name : *requested_names) {
            if (!seen.insert(req_name).second) {
                continue;
            }
            MatVarPtr matvar;
            struct VarGuard {
                MatVarPtr& v;
                decltype(free_matvar_locked)& fn;
                ~VarGuard() { fn(v); }
            } var_guard{matvar, free_matvar_locked};
            {
                nb::gil_scoped_release release;
                std::unique_lock<std::mutex> h5_lock(pymatio::hdf5_mutex(), std::defer_lock);
                if (lock_hdf5) {
                    h5_lock.lock();
                }
                matvar.reset(Mat_VarRead(matfp.get(), req_name.c_str()));
            }
            if (!matvar) {
                continue;
            }
            try {
                logger.log("in matvar->name: {:s}", req_name);
                mat_dict[nb::str(req_name.c_str(), req_name.size())] =
                    matvar_to_pyobject(matvar.get(), 0, ctx);
                logger.log("out matvar->name: {:s}", req_name);
            } catch (const std::exception& e) {
                logger.log("Error processing variable '{:s}': {:s}", req_name, e.what());
                throw std::runtime_error(pymatio::format_str("Error processing variable '{}': {}", req_name, e.what()));
            }
        }
        return mat_dict;
    }

    size_t unnamed_index = 0;
    std::string name_storage;

    while (true) {
        MatVarPtr matvar;
        struct VarGuard {
            MatVarPtr& v;
            decltype(free_matvar_locked)& fn;
            ~VarGuard() { fn(v); }
        } var_guard{matvar, free_matvar_locked};
        {
            nb::gil_scoped_release release;
            std::unique_lock<std::mutex> h5_lock(pymatio::hdf5_mutex(), std::defer_lock);
            if (lock_hdf5) {
                h5_lock.lock();
            }
            matvar.reset(Mat_VarReadNext(matfp.get()));
        }
        if (!matvar) {
            break;
        }
        const char* name = matvar->name;
        if (name == nullptr) {
            if (PyErr_WarnFormat(
                PyExc_RuntimeWarning, 2,
                "Encountered unnamed variable; assigning automatic name."
            ) < 0) {
                throw nb::python_error();
            }
            name_storage = pymatio::format_str("__unnamed_{}__", unnamed_index++);
            name = name_storage.c_str();
        }
        try {
            logger.log("in matvar->name: {:s}", name);
            mat_dict[name] = matvar_to_pyobject(matvar.get(), 0, ctx);
            logger.log("out matvar->name: {:s}", name);
        } catch (const std::exception& e) {
            logger.log("Error processing variable '{:s}': {:s}", name, e.what());
            throw std::runtime_error(pymatio::format_str("Error processing variable '{}': {}", name, e.what()));
        }
    }

    return mat_dict;
}

const char* matio_class_to_whosmat_name(int class_type) {
    switch (class_type) {
        case MAT_C_CELL: return "cell";
        case MAT_C_STRUCT: return "struct";
        case MAT_C_OBJECT: return "object";
        case MAT_C_CHAR: return "char";
        case MAT_C_SPARSE: return "sparse";
        case MAT_C_DOUBLE: return "double";
        case MAT_C_SINGLE: return "single";
        case MAT_C_INT8: return "int8";
        case MAT_C_UINT8: return "uint8";
        case MAT_C_INT16: return "int16";
        case MAT_C_UINT16: return "uint16";
        case MAT_C_INT32: return "int32";
        case MAT_C_UINT32: return "uint32";
        case MAT_C_INT64: return "int64";
        case MAT_C_UINT64: return "uint64";
        case MAT_C_FUNCTION: return "function";
        case MAT_C_OPAQUE: return "opaque";
        default: return "unknown";
    }
}

nb::list whosmat(const std::filesystem::path& filename, bool appendmat = true) {
    std::filesystem::path resolved = filename;
    if (!std::filesystem::exists(resolved) && appendmat) {
        std::string s = resolved.string();
        if (s.size() < 4 || s.compare(s.size() - 4, 4, ".mat") != 0) {
            std::filesystem::path with_ext(s + ".mat");
            if (std::filesystem::exists(with_ext)) {
                resolved = std::move(with_ext);
            }
        }
    }
    const std::string filename_str = resolved.string();
    if (!std::filesystem::exists(resolved)) {
        PyErr_SetString(PyExc_FileNotFoundError, ("No such MAT file: " + filename_str).c_str());
        throw nb::python_error();
    }

    struct VarInfo {
        std::string name;
        std::vector<size_t> shape;
        const char* data_class;
    };
    std::vector<VarInfo> infos;

    {
        nb::gil_scoped_release release;
        const bool needs_hdf5_lock = pymatio::is_mat73_file(filename_str);
        std::unique_lock<std::mutex> h5_lock(pymatio::hdf5_mutex(), std::defer_lock);
        if (needs_hdf5_lock) {
            h5_lock.lock();
        }
        MatFilePtr matfp(Mat_Open(filename_str.c_str(), MAT_ACC_RDONLY));
        if (!matfp) {
            throw std::runtime_error("Failed to open MAT file: " + filename_str);
        }
        if (!needs_hdf5_lock && matfp->version == MAT_FT_MAT73) {
            h5_lock.lock();
        }
        while (true) {
            MatVarPtr matvar(Mat_VarReadNextInfo(matfp.get()));
            if (!matvar) {
                break;
            }
            VarInfo info;
            info.name = matvar->name ? std::string(matvar->name) : std::string();
            if (matvar->dims && matvar->rank > 0) {
                info.shape.assign(matvar->dims, matvar->dims + matvar->rank);
            }
            info.data_class = matio_class_to_whosmat_name(matvar->class_type);
            infos.push_back(std::move(info));
        }
    }

    nb::list out;
    for (const auto& info : infos) {
        nb::list dims_list;
        for (size_t d : info.shape) {
            dims_list.append(nb::int_(d));
        }
        out.append(nb::make_tuple(
            nb::str(info.name.c_str(), info.name.size()),
            nb::tuple(dims_list),
            nb::str(info.data_class)
        ));
    }
    return out;
}

nb::tuple get_library_version() {
    int version[3];
    Mat_GetLibraryVersion(version, version + 1, version + 2);
    return nb::make_tuple(version[0], version[1], version[2]);
}

}  // namespace

NB_MODULE(libpymatio, m) {
    m.def(
        "loadmat",
        &loadmat,
        "Load a MAT file",
        nb::arg("filename"),
        nb::kw_only(),
        nb::arg("simplify_cells") = false,
        nb::arg("debug_log_enabled") = false,
        nb::arg("variable_names") = nb::none()
    );

    m.def(
        "savemat",
        &pymatio::savemat,
        "Save a dictionary of variables to a MAT file (MAT4, MAT5, or MAT7.3)",
        nb::arg("filename"),
        nb::arg("mdict"),
        nb::kw_only(),
        nb::arg("appendmat") = true,
        nb::arg("format") = "5",
        nb::arg("long_field_names") = false,
        nb::arg("do_compression") = false,
        nb::arg("oned_as") = "row",
        nb::arg("header") = nb::none()
    );

    m.def(
        "whosmat",
        &whosmat,
        "List variables inside a MAT file without loading their data",
        nb::arg("filename"),
        nb::kw_only(),
        nb::arg("appendmat") = true
    );

    m.def("get_library_version", &get_library_version, "Get the version of the library.");

    pymatio::register_lazy_bindings(m);
}
