#include "lazy_hdf5.h"

#include <hdf5.h>
#include <matio.h>
#include <nanobind/ndarray.h>
#include <nanobind/stl/complex.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/vector.h>

#include <algorithm>
#include <complex>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

#include "matio_utils.h"
#include "savemat.h"

namespace nb = nanobind;

namespace pymatio {

namespace {

struct H5ObjGuard {
    hid_t id = H5I_INVALID_HID;
    explicit H5ObjGuard(hid_t i = H5I_INVALID_HID) : id(i) {}
    ~H5ObjGuard() {
        if (id >= 0) {
            H5Oclose(id);
        }
    }
    H5ObjGuard(const H5ObjGuard&) = delete;
    H5ObjGuard& operator=(const H5ObjGuard&) = delete;
};

struct H5SpaceGuard {
    hid_t id = H5I_INVALID_HID;
    explicit H5SpaceGuard(hid_t i = H5I_INVALID_HID) : id(i) {}
    ~H5SpaceGuard() {
        if (id >= 0) {
            H5Sclose(id);
        }
    }
    H5SpaceGuard(const H5SpaceGuard&) = delete;
    H5SpaceGuard& operator=(const H5SpaceGuard&) = delete;
};

struct H5TypeGuard {
    hid_t id = H5I_INVALID_HID;
    explicit H5TypeGuard(hid_t i = H5I_INVALID_HID) : id(i) {}
    ~H5TypeGuard() {
        if (id >= 0) {
            H5Tclose(id);
        }
    }
    H5TypeGuard(const H5TypeGuard&) = delete;
    H5TypeGuard& operator=(const H5TypeGuard&) = delete;
};

struct H5AttrGuard {
    hid_t id = H5I_INVALID_HID;
    explicit H5AttrGuard(hid_t i = H5I_INVALID_HID) : id(i) {}
    ~H5AttrGuard() {
        if (id >= 0) {
            H5Aclose(id);
        }
    }
    H5AttrGuard(const H5AttrGuard&) = delete;
    H5AttrGuard& operator=(const H5AttrGuard&) = delete;
};

std::string read_str_attr_unlocked(hid_t obj_id, const char* attr_name) {
    htri_t exists = H5Aexists(obj_id, attr_name);
    if (exists <= 0) {
        return {};
    }
    H5AttrGuard attr(H5Aopen(obj_id, attr_name, H5P_DEFAULT));
    if (attr.id < 0) {
        return {};
    }
    H5TypeGuard ftype(H5Aget_type(attr.id));
    if (ftype.id < 0 || H5Tget_class(ftype.id) != H5T_STRING) {
        return {};
    }
    if (H5Tis_variable_str(ftype.id) > 0) {
        char* cstr = nullptr;
        H5TypeGuard mtype(H5Tcopy(H5T_C_S1));
        H5Tset_size(mtype.id, H5T_VARIABLE);
        if (H5Aread(attr.id, mtype.id, &cstr) >= 0 && cstr != nullptr) {
            std::string res(cstr);
            H5free_memory(cstr);
            return res;
        }
        return {};
    }
    size_t sz = H5Tget_size(ftype.id);
    if (sz == 0) {
        return {};
    }
    std::string buf(sz, '\0');
    H5TypeGuard mtype(H5Tcopy(H5T_C_S1));
    H5Tset_size(mtype.id, sz);
    H5Tset_strpad(mtype.id, H5T_STR_NULLTERM);
    if (H5Aread(attr.id, mtype.id, buf.data()) < 0) {
        return {};
    }
    auto nul = buf.find('\0');
    if (nul != std::string::npos) {
        buf.resize(nul);
    }
    return buf;
}

int read_int_attr_unlocked(hid_t obj_id, const char* attr_name, int default_val = 0) {
    htri_t exists = H5Aexists(obj_id, attr_name);
    if (exists <= 0) {
        return default_val;
    }
    H5AttrGuard attr(H5Aopen(obj_id, attr_name, H5P_DEFAULT));
    if (attr.id < 0) {
        return default_val;
    }
    int val = default_val;
    if (H5Aread(attr.id, H5T_NATIVE_INT, &val) < 0) {
        return default_val;
    }
    return val;
}

enum class ElemKind {
    Float64,
    Float32,
    Int8,
    UInt8,
    Int16,
    UInt16,
    Int32,
    UInt32,
    Int64,
    UInt64,
    Bool,
    Complex128,
    Complex64,
    Unknown,
};

struct DtypeDesc {
    ElemKind kind = ElemKind::Unknown;
    size_t itemsize = 0;
    const char* np_name = "";
};

DtypeDesc classify_h5_dtype_unlocked(hid_t ftype, const std::string& matlab_class) {
    if (matlab_class == "logical") {
        return {ElemKind::Bool, 1, "bool"};
    }
    H5T_class_t tcls = H5Tget_class(ftype);
    if (tcls == H5T_COMPOUND) {
        int nmem = H5Tget_nmembers(ftype);
        if (nmem == 2) {
            H5TypeGuard m0(H5Tget_member_type(ftype, 0));
            if (m0.id >= 0 && H5Tget_class(m0.id) == H5T_FLOAT) {
                if (H5Tget_size(m0.id) == 4) {
                    return {ElemKind::Complex64, sizeof(std::complex<float>), "complex64"};
                }
                return {ElemKind::Complex128, sizeof(std::complex<double>), "complex128"};
            }
            return {ElemKind::Complex128, sizeof(std::complex<double>), "complex128"};
        }
        return {};
    }
    if (matlab_class == "double" || (tcls == H5T_FLOAT && H5Tget_size(ftype) == 8)) {
        return {ElemKind::Float64, 8, "float64"};
    }
    if (matlab_class == "single" || (tcls == H5T_FLOAT && H5Tget_size(ftype) == 4)) {
        return {ElemKind::Float32, 4, "float32"};
    }
    if (matlab_class == "int8") return {ElemKind::Int8, 1, "int8"};
    if (matlab_class == "uint8") return {ElemKind::UInt8, 1, "uint8"};
    if (matlab_class == "int16") return {ElemKind::Int16, 2, "int16"};
    if (matlab_class == "uint16") return {ElemKind::UInt16, 2, "uint16"};
    if (matlab_class == "int32") return {ElemKind::Int32, 4, "int32"};
    if (matlab_class == "uint32") return {ElemKind::UInt32, 4, "uint32"};
    if (matlab_class == "int64") return {ElemKind::Int64, 8, "int64"};
    if (matlab_class == "uint64") return {ElemKind::UInt64, 8, "uint64"};

    if (tcls == H5T_INTEGER) {
        size_t sz = H5Tget_size(ftype);
        H5T_sign_t sgn = H5Tget_sign(ftype);
        bool is_signed = (sgn != H5T_SGN_NONE);
        if (sz == 1) return is_signed ? DtypeDesc{ElemKind::Int8, 1, "int8"} : DtypeDesc{ElemKind::UInt8, 1, "uint8"};
        if (sz == 2) return is_signed ? DtypeDesc{ElemKind::Int16, 2, "int16"} : DtypeDesc{ElemKind::UInt16, 2, "uint16"};
        if (sz == 4) return is_signed ? DtypeDesc{ElemKind::Int32, 4, "int32"} : DtypeDesc{ElemKind::UInt32, 4, "uint32"};
        if (sz == 8) return is_signed ? DtypeDesc{ElemKind::Int64, 8, "int64"} : DtypeDesc{ElemKind::UInt64, 8, "uint64"};
    }
    return {};
}

hid_t make_mem_type_unlocked(ElemKind kind) {
    switch (kind) {
        case ElemKind::Float64: return H5Tcopy(H5T_NATIVE_DOUBLE);
        case ElemKind::Float32: return H5Tcopy(H5T_NATIVE_FLOAT);
        case ElemKind::Int8: return H5Tcopy(H5T_NATIVE_INT8);
        case ElemKind::UInt8: return H5Tcopy(H5T_NATIVE_UINT8);
        case ElemKind::Int16: return H5Tcopy(H5T_NATIVE_INT16);
        case ElemKind::UInt16: return H5Tcopy(H5T_NATIVE_UINT16);
        case ElemKind::Int32: return H5Tcopy(H5T_NATIVE_INT32);
        case ElemKind::UInt32: return H5Tcopy(H5T_NATIVE_UINT32);
        case ElemKind::Int64: return H5Tcopy(H5T_NATIVE_INT64);
        case ElemKind::UInt64: return H5Tcopy(H5T_NATIVE_UINT64);
        case ElemKind::Bool: return H5Tcopy(H5T_NATIVE_UINT8);
        case ElemKind::Complex128: {
            hid_t ct = H5Tcreate(H5T_COMPOUND, sizeof(std::complex<double>));
            H5Tinsert(ct, "real", 0, H5T_NATIVE_DOUBLE);
            H5Tinsert(ct, "imag", sizeof(double), H5T_NATIVE_DOUBLE);
            return ct;
        }
        case ElemKind::Complex64: {
            hid_t ct = H5Tcreate(H5T_COMPOUND, sizeof(std::complex<float>));
            H5Tinsert(ct, "real", 0, H5T_NATIVE_FLOAT);
            H5Tinsert(ct, "imag", sizeof(float), H5T_NATIVE_FLOAT);
            return ct;
        }
        default:
            return H5I_INVALID_HID;
    }
}

template <typename T>
nb::object wrap_f_order_buffer(void* raw_buf, const std::vector<size_t>& matlab_shape) {
    nb::capsule owner(raw_buf, [](void* p) noexcept { std::free(p); });
    std::vector<int64_t> strides(matlab_shape.size(), 1);
    for (size_t i = 1; i < matlab_shape.size(); ++i) {
        strides[i] = strides[i - 1] * static_cast<int64_t>(matlab_shape[i - 1]);
    }
    return nb::cast(
        nb::ndarray<nb::numpy, T>(
            static_cast<T*>(raw_buf),
            matlab_shape.size(),
            matlab_shape.data(),
            owner,
            strides.data()
        )
    );
}

nb::object wrap_typed_buffer(ElemKind kind, void* raw_buf, const std::vector<size_t>& matlab_shape) {
    switch (kind) {
        case ElemKind::Float64: return wrap_f_order_buffer<double>(raw_buf, matlab_shape);
        case ElemKind::Float32: return wrap_f_order_buffer<float>(raw_buf, matlab_shape);
        case ElemKind::Int8: return wrap_f_order_buffer<int8_t>(raw_buf, matlab_shape);
        case ElemKind::UInt8: return wrap_f_order_buffer<uint8_t>(raw_buf, matlab_shape);
        case ElemKind::Int16: return wrap_f_order_buffer<int16_t>(raw_buf, matlab_shape);
        case ElemKind::UInt16: return wrap_f_order_buffer<uint16_t>(raw_buf, matlab_shape);
        case ElemKind::Int32: return wrap_f_order_buffer<int32_t>(raw_buf, matlab_shape);
        case ElemKind::UInt32: return wrap_f_order_buffer<uint32_t>(raw_buf, matlab_shape);
        case ElemKind::Int64: return wrap_f_order_buffer<int64_t>(raw_buf, matlab_shape);
        case ElemKind::UInt64: return wrap_f_order_buffer<uint64_t>(raw_buf, matlab_shape);
        case ElemKind::Bool: return wrap_f_order_buffer<bool>(raw_buf, matlab_shape);
        case ElemKind::Complex128: return wrap_f_order_buffer<std::complex<double>>(raw_buf, matlab_shape);
        case ElemKind::Complex64: return wrap_f_order_buffer<std::complex<float>>(raw_buf, matlab_shape);
        default:
            std::free(raw_buf);
            throw std::runtime_error("Unsupported HDF5 element dtype");
    }
}

nb::object scalar_from_bytes(ElemKind kind, const void* buf) {
    switch (kind) {
        case ElemKind::Float64: return nb::float_(*static_cast<const double*>(buf));
        case ElemKind::Float32: return nb::float_(static_cast<double>(*static_cast<const float*>(buf)));
        case ElemKind::Int8: return nb::int_(*static_cast<const int8_t*>(buf));
        case ElemKind::UInt8: return nb::int_(*static_cast<const uint8_t*>(buf));
        case ElemKind::Int16: return nb::int_(*static_cast<const int16_t*>(buf));
        case ElemKind::UInt16: return nb::int_(*static_cast<const uint16_t*>(buf));
        case ElemKind::Int32: return nb::int_(*static_cast<const int32_t*>(buf));
        case ElemKind::UInt32: return nb::int_(*static_cast<const uint32_t*>(buf));
        case ElemKind::Int64: return nb::int_(*static_cast<const int64_t*>(buf));
        case ElemKind::UInt64: return nb::int_(*static_cast<const uint64_t*>(buf));
        case ElemKind::Bool: return nb::bool_(*static_cast<const uint8_t*>(buf) != 0);
        case ElemKind::Complex128: {
            const auto& c = *static_cast<const std::complex<double>*>(buf);
            return nb::cast(c);
        }
        case ElemKind::Complex64: {
            const auto& c = *static_cast<const std::complex<float>*>(buf);
            return nb::cast(std::complex<double>(c.real(), c.imag()));
        }
        default:
            throw std::runtime_error("Unsupported scalar dtype");
    }
}

std::string decode_char_buffer(const void* buf, size_t count, size_t unit_bytes) {
    if (count == 0) {
        return {};
    }
    if (unit_bytes == 2) {
        return utf16_native_to_utf8(std::string_view(static_cast<const char*>(buf), count * 2));
    }
    if (unit_bytes == 4) {
        return utf32_native_to_utf8(std::string_view(static_cast<const char*>(buf), count * 4));
    }
    return latin1_to_utf8(std::string_view(static_cast<const char*>(buf), count));
}

std::vector<std::string> list_group_unlocked(hid_t grp_id, bool is_root) {
    std::vector<std::string> names;
    hsize_t idx = 0;
    struct Ctx {
        std::vector<std::string>* names;
        bool is_root;
    } ctx{&names, is_root};

    auto cb = [](hid_t, const char* name, const H5L_info2_t*, void* op_data) -> herr_t {
        auto* c = static_cast<Ctx*>(op_data);
        if (c->is_root && (std::strcmp(name, "#refs#") == 0 || std::strcmp(name, "#subsystem#") == 0)) {
            return 0;
        }
        c->names->emplace_back(name);
        return 0;
    };
    H5Literate2(grp_id, H5_INDEX_NAME, H5_ITER_NATIVE, &idx, cb, &ctx);
    return names;
}

std::string get_obj_name_unlocked(hid_t obj_id) {
    ssize_t len = H5Iget_name(obj_id, nullptr, 0);
    if (len <= 0) {
        return {};
    }
    std::string path(static_cast<size_t>(len), '\0');
    H5Iget_name(obj_id, path.data(), static_cast<size_t>(len) + 1);
    return path;
}

struct NodeInspectResult {
    // kind: "value_scalar", "value_str", "value_none", "empty", "struct",
    //       "struct_array", "array", "cell", "char_array", "fallback"
    std::string kind;
    std::string path;
    std::vector<size_t> shape;
    std::string dtype_str;
    std::string matlab_class;
    ElemKind elem_kind = ElemKind::Unknown;
    alignas(16) unsigned char scalar_buf[16] = {};
    std::string str_val;
    std::vector<std::string> field_names;
};

NodeInspectResult inspect_obj_unlocked(hid_t obj_id, const std::string& obj_path) {
    NodeInspectResult res;
    res.path = obj_path;

    H5I_type_t itype = H5Iget_type(obj_id);
    std::string mclass = read_str_attr_unlocked(obj_id, "MATLAB_class");
    res.matlab_class = mclass;

    if (itype == H5I_GROUP) {
        if (mclass == "sparse" || mclass == "object" || mclass == "opaque" || mclass == "function_handle") {
            res.kind = "fallback";
            return res;
        }
        std::vector<std::string> children = list_group_unlocked(obj_id, obj_path == "/");
        if (!children.empty()) {
            H5ObjGuard first(H5Oopen(obj_id, children[0].c_str(), H5P_DEFAULT));
            if (first.id >= 0 && H5Iget_type(first.id) == H5I_DATASET) {
                H5TypeGuard ft(H5Dget_type(first.id));
                std::string child_cls = read_str_attr_unlocked(first.id, "MATLAB_class");
                if (ft.id >= 0 && H5Tget_class(ft.id) == H5T_REFERENCE && child_cls.empty()) {
                    // Non-1x1 MATLAB struct array: each field is an H5T_REFERENCE dataset without MATLAB_class
                    H5SpaceGuard sp(H5Dget_space(first.id));
                    int rank = H5Sget_simple_extent_ndims(sp.id);
                    if (rank > 0) {
                        std::vector<hsize_t> h5_dims(static_cast<size_t>(rank));
                        H5Sget_simple_extent_dims(sp.id, h5_dims.data(), nullptr);
                        res.shape.resize(static_cast<size_t>(rank));
                        for (int k = 0; k < rank; ++k) {
                            res.shape[static_cast<size_t>(k)] = static_cast<size_t>(h5_dims[static_cast<size_t>(rank - 1 - k)]);
                        }
                    }
                    res.kind = "struct_array";
                    res.field_names = std::move(children);
                    if (res.path.empty()) {
                        res.path = get_obj_name_unlocked(obj_id);
                    }
                    return res;
                }
            }
        }
        res.kind = "struct";
        res.field_names = std::move(children);
        if (res.path.empty()) {
            res.path = get_obj_name_unlocked(obj_id);
        }
        return res;
    }

    if (itype != H5I_DATASET) {
        res.kind = "fallback";
        return res;
    }

    int is_empty = read_int_attr_unlocked(obj_id, "MATLAB_empty", 0);
    if (is_empty == 1) {
        if (mclass == "char") {
            res.kind = "value_str";
            res.str_val.clear();
            return res;
        }
        H5SpaceGuard sp(H5Dget_space(obj_id));
        hssize_t npts = H5Sget_simple_extent_npoints(sp.id);
        if (npts > 0 && npts <= 32) {
            std::vector<uint64_t> dims_u64(static_cast<size_t>(npts), 0);
            if (H5Dread(obj_id, H5T_NATIVE_UINT64, H5S_ALL, H5S_ALL, H5P_DEFAULT, dims_u64.data()) >= 0) {
                res.shape.reserve(static_cast<size_t>(npts));
                for (uint64_t d : dims_u64) {
                    res.shape.push_back(static_cast<size_t>(d));
                }
            }
        }
        H5TypeGuard ft(H5Dget_type(obj_id));
        DtypeDesc dd = classify_h5_dtype_unlocked(ft.id, mclass);
        res.dtype_str = dd.np_name[0] ? dd.np_name : "float64";
        res.kind = "empty";
        return res;
    }

    H5SpaceGuard sp(H5Dget_space(obj_id));
    int rank = H5Sget_simple_extent_ndims(sp.id);
    std::vector<hsize_t> h5_dims;
    if (rank > 0) {
        h5_dims.resize(static_cast<size_t>(rank));
        H5Sget_simple_extent_dims(sp.id, h5_dims.data(), nullptr);
        res.shape.resize(static_cast<size_t>(rank));
        for (int k = 0; k < rank; ++k) {
            res.shape[static_cast<size_t>(k)] = static_cast<size_t>(h5_dims[static_cast<size_t>(rank - 1 - k)]);
        }
    }
    hssize_t npts = H5Sget_simple_extent_npoints(sp.id);

    H5TypeGuard ft(H5Dget_type(obj_id));
    H5T_class_t tcls = H5Tget_class(ft.id);

    if (mclass == "cell" || tcls == H5T_REFERENCE) {
        // Under simplify_cells semantics, unpack 1x1 cell automatically
        if (npts == 1) {
            hobj_ref_t ref = 0;
            if (H5Dread(obj_id, H5T_STD_REF_OBJ, H5S_ALL, H5S_ALL, H5P_DEFAULT, &ref) >= 0) {
                if (ref == 0) {
                    res.kind = "value_none";
                    return res;
                }
                H5ObjGuard target(H5Rdereference2(obj_id, H5P_DEFAULT, H5R_OBJECT, &ref));
                if (target.id < 0) {
                    res.kind = "value_none";
                    return res;
                }
                return inspect_obj_unlocked(target.id, "");
            }
        }
        res.kind = "cell";
        if (res.path.empty()) {
            res.path = get_obj_name_unlocked(obj_id);
        }
        return res;
    }

    if (mclass == "char") {
        // Single row or 1D char array -> directly decode to Python str
        if (npts <= 0) {
            res.kind = "value_str";
            res.str_val.clear();
            return res;
        }
        if (rank <= 1 || (rank == 2 && res.shape[0] == 1)) {
            size_t unit = H5Tget_size(ft.id);
            if (unit != 1 && unit != 2 && unit != 4) {
                unit = 2;
            }
            hid_t mtype_id = (unit == 2) ? H5T_NATIVE_UINT16 : (unit == 4 ? H5T_NATIVE_UINT32 : H5T_NATIVE_UINT8);
            std::vector<unsigned char> buf(static_cast<size_t>(npts) * unit);
            if (H5Dread(obj_id, mtype_id, H5S_ALL, H5S_ALL, H5P_DEFAULT, buf.data()) >= 0) {
                res.kind = "value_str";
                res.str_val = decode_char_buffer(buf.data(), static_cast<size_t>(npts), unit);
                return res;
            }
        }
        res.kind = "char_array";
        res.dtype_str = "U";
        if (res.path.empty()) {
            res.path = get_obj_name_unlocked(obj_id);
        }
        return res;
    }

    DtypeDesc dd = classify_h5_dtype_unlocked(ft.id, mclass);
    if (dd.kind == ElemKind::Unknown) {
        res.kind = "fallback";
        return res;
    }

    // 1x1 scalar -> directly read and unpack
    if (npts == 1) {
        H5TypeGuard mt(make_mem_type_unlocked(dd.kind));
        if (mt.id >= 0 && H5Dread(obj_id, mt.id, H5S_ALL, H5S_ALL, H5P_DEFAULT, res.scalar_buf) >= 0) {
            res.kind = "value_scalar";
            res.elem_kind = dd.kind;
            return res;
        }
    }

    res.kind = "array";
    res.dtype_str = dd.np_name;
    res.elem_kind = dd.kind;
    if (res.path.empty()) {
        res.path = get_obj_name_unlocked(obj_id);
    }
    return res;
}

nb::tuple to_py_node_result(const NodeInspectResult& res) {
    if (res.kind == "value_scalar") {
        return nb::make_tuple("value", scalar_from_bytes(res.elem_kind, res.scalar_buf), nb::none(), nb::none());
    }
    if (res.kind == "value_str") {
        return nb::make_tuple("value", nb::str(res.str_val.c_str(), res.str_val.size()), nb::none(), nb::none());
    }
    if (res.kind == "value_none") {
        return nb::make_tuple("value", nb::none(), nb::none(), nb::none());
    }
    nb::list shape_list;
    for (size_t d : res.shape) {
        shape_list.append(nb::int_(d));
    }
    if (res.kind == "struct" || res.kind == "struct_array") {
        nb::list fields;
        for (const auto& f : res.field_names) {
            fields.append(nb::str(f.c_str(), f.size()));
        }
        return nb::make_tuple(res.kind, res.path, nb::tuple(shape_list), fields);
    }
    return nb::make_tuple(res.kind, res.path, nb::tuple(shape_list), res.dtype_str);
}

class Hdf5LazyFile {
public:
    explicit Hdf5LazyFile(const std::string& path) : path_(path) {
        nb::gil_scoped_release release;
        std::lock_guard<std::mutex> lock(hdf5_mutex());
        file_id_ = H5Fopen(path.c_str(), H5F_ACC_RDONLY, H5P_DEFAULT);
        if (file_id_ < 0) {
            throw std::runtime_error("Failed to open HDF5/MAT7.3 file: " + path);
        }
    }

    ~Hdf5LazyFile() {
        close_no_gil_check();
    }

    Hdf5LazyFile(const Hdf5LazyFile&) = delete;
    Hdf5LazyFile& operator=(const Hdf5LazyFile&) = delete;

    bool is_open() const { return file_id_ >= 0; }

    void close() {
        nb::gil_scoped_release release;
        close_no_gil_check();
    }

    std::vector<std::string> list_group(const std::string& path) {
        ensure_open();
        std::vector<std::string> out;
        {
            nb::gil_scoped_release release;
            std::lock_guard<std::mutex> lock(hdf5_mutex());
            if (file_id_ < 0) {
                throw std::runtime_error("I/O operation on closed MatFile");
            }
            H5ObjGuard grp(H5Oopen(file_id_, path.c_str(), H5P_DEFAULT));
            if (grp.id < 0) {
                throw std::runtime_error("HDF5 path not found: " + path);
            }
            out = list_group_unlocked(grp.id, path == "/");
        }
        return out;
    }

    nb::tuple get_node(const std::string& path) {
        ensure_open();
        NodeInspectResult res;
        {
            nb::gil_scoped_release release;
            std::lock_guard<std::mutex> lock(hdf5_mutex());
            if (file_id_ < 0) {
                throw std::runtime_error("I/O operation on closed MatFile");
            }
            if (path != "/" && H5Lexists(file_id_, path.c_str(), H5P_DEFAULT) <= 0) {
                throw nb::key_error(path.c_str());
            }
            H5ObjGuard obj(H5Oopen(file_id_, path.c_str(), H5P_DEFAULT));
            if (obj.id < 0) {
                throw std::runtime_error("Failed to open HDF5 path: " + path);
            }
            res = inspect_obj_unlocked(obj.id, path);
        }
        return to_py_node_result(res);
    }

    nb::object read_slice(
        const std::string& path,
        const std::vector<size_t>& starts,
        const std::vector<size_t>& counts,
        const std::vector<size_t>& steps
    ) {
        ensure_open();
        ElemKind elem_kind = ElemKind::Unknown;
        void* raw_buf = nullptr;
        size_t total_elems = 1;
        for (size_t c : counts) {
            total_elems *= c;
        }

        {
            nb::gil_scoped_release release;
            std::lock_guard<std::mutex> lock(hdf5_mutex());
            if (file_id_ < 0) {
                throw std::runtime_error("I/O operation on closed MatFile");
            }
            H5ObjGuard dset(H5Oopen(file_id_, path.c_str(), H5P_DEFAULT));
            if (dset.id < 0 || H5Iget_type(dset.id) != H5I_DATASET) {
                throw std::runtime_error("HDF5 dataset not found: " + path);
            }
            std::string mclass = read_str_attr_unlocked(dset.id, "MATLAB_class");
            H5TypeGuard ft(H5Dget_type(dset.id));
            DtypeDesc dd = classify_h5_dtype_unlocked(ft.id, mclass);
            if (dd.kind == ElemKind::Unknown) {
                throw std::runtime_error("Unsupported HDF5 dataset dtype at: " + path);
            }
            elem_kind = dd.kind;

            H5SpaceGuard fspace(H5Dget_space(dset.id));
            int rank = H5Sget_simple_extent_ndims(fspace.id);
            if (rank < 0 || static_cast<size_t>(rank) != starts.size() ||
                starts.size() != counts.size() || starts.size() != steps.size()) {
                throw std::invalid_argument("Slice rank mismatch for dataset: " + path);
            }

            if (total_elems == 0) {
                raw_buf = nullptr;
            } else {
                std::vector<hsize_t> h5_start(static_cast<size_t>(rank));
                std::vector<hsize_t> h5_stride(static_cast<size_t>(rank));
                std::vector<hsize_t> h5_count(static_cast<size_t>(rank));
                for (int k = 0; k < rank; ++k) {
                    size_t mk = static_cast<size_t>(rank - 1 - k);
                    h5_start[static_cast<size_t>(k)] = static_cast<hsize_t>(starts[mk]);
                    h5_stride[static_cast<size_t>(k)] = static_cast<hsize_t>(steps[mk]);
                    h5_count[static_cast<size_t>(k)] = static_cast<hsize_t>(counts[mk]);
                }

                if (H5Sselect_hyperslab(
                        fspace.id, H5S_SELECT_SET,
                        h5_start.data(), h5_stride.data(), h5_count.data(), nullptr
                    ) < 0) {
                    throw std::runtime_error("H5Sselect_hyperslab failed for: " + path);
                }

                H5SpaceGuard mspace(H5Screate_simple(rank, h5_count.data(), nullptr));
                H5TypeGuard mtype(make_mem_type_unlocked(dd.kind));
                raw_buf = std::malloc(total_elems * dd.itemsize);
                if (!raw_buf) {
                    throw std::bad_alloc();
                }
                if (H5Dread(dset.id, mtype.id, mspace.id, fspace.id, H5P_DEFAULT, raw_buf) < 0) {
                    std::free(raw_buf);
                    raw_buf = nullptr;
                    throw std::runtime_error("H5Dread failed for: " + path);
                }
            }
        }

        if (total_elems == 0) {
            auto np = nb::module_::import_("numpy");
            nb::list shape_list;
            for (size_t c : counts) {
                shape_list.append(nb::int_(c));
            }
            const char* dt = "float64";
            switch (elem_kind) {
                case ElemKind::Float64: dt = "float64"; break;
                case ElemKind::Float32: dt = "float32"; break;
                case ElemKind::Int8: dt = "int8"; break;
                case ElemKind::UInt8: dt = "uint8"; break;
                case ElemKind::Int16: dt = "int16"; break;
                case ElemKind::UInt16: dt = "uint16"; break;
                case ElemKind::Int32: dt = "int32"; break;
                case ElemKind::UInt32: dt = "uint32"; break;
                case ElemKind::Int64: dt = "int64"; break;
                case ElemKind::UInt64: dt = "uint64"; break;
                case ElemKind::Bool: dt = "bool"; break;
                case ElemKind::Complex128: dt = "complex128"; break;
                case ElemKind::Complex64: dt = "complex64"; break;
                default: break;
            }
            return np.attr("empty")(nb::tuple(shape_list), nb::arg("dtype") = dt, nb::arg("order") = "F");
        }
        return wrap_typed_buffer(elem_kind, raw_buf, counts);
    }

    nb::tuple read_ref_item(const std::string& path, const std::vector<size_t>& matlab_indices) {
        const std::vector<size_t> ones(matlab_indices.size(), 1);
        return to_py_node_result(read_refs(path, matlab_indices, ones, ones).front());
    }

    std::vector<NodeInspectResult> read_refs(
        const std::string& path, const std::vector<size_t>& starts,
        const std::vector<size_t>& counts, const std::vector<size_t>& steps
    ) {
        ensure_open();
        std::vector<NodeInspectResult> nodes;
        {
            nb::gil_scoped_release release;
            std::lock_guard<std::mutex> lock(hdf5_mutex());
            if (file_id_ < 0) {
                throw std::runtime_error("I/O operation on closed MatFile");
            }
            H5ObjGuard dset(H5Oopen(file_id_, path.c_str(), H5P_DEFAULT));
            if (dset.id < 0 || H5Iget_type(dset.id) != H5I_DATASET) {
                throw std::runtime_error("HDF5 reference dataset not found: " + path);
            }
            H5SpaceGuard fspace(H5Dget_space(dset.id));
            int rank = H5Sget_simple_extent_ndims(fspace.id);
            if (rank <= 0 || static_cast<size_t>(rank) != starts.size() ||
                starts.size() != counts.size() || starts.size() != steps.size()) {
                throw std::invalid_argument("Cell index rank mismatch for: " + path);
            }
            std::vector<hsize_t> start(starts.rbegin(), starts.rend());
            std::vector<hsize_t> count(counts.rbegin(), counts.rend());
            std::vector<hsize_t> stride(steps.rbegin(), steps.rend());
            if (H5Sselect_hyperslab(fspace.id, H5S_SELECT_SET, start.data(), stride.data(),
                                    count.data(), nullptr) < 0 || H5Sselect_valid(fspace.id) <= 0) {
                throw std::runtime_error("Invalid cell selection: " + path);
            }
            auto n = H5Sget_select_npoints(fspace.id);
            if (n < 0) {
                throw std::runtime_error("Invalid cell count: " + path);
            }
            hsize_t size = static_cast<hsize_t>(n);
            H5SpaceGuard mspace(H5Screate_simple(1, &size, nullptr));
            std::vector<hobj_ref_t> refs(size);
            if (H5Dread(dset.id, H5T_STD_REF_OBJ, mspace.id, fspace.id, H5P_DEFAULT, refs.data()) < 0) {
                throw std::runtime_error("H5Dread ref failed for: " + path);
            }
            nodes.resize(size);
            for (size_t i = 0; i < size; ++i) {
                nodes[i].kind = "value_none";
                if (!refs[i]) continue;
                H5ObjGuard target(H5Rdereference2(file_id_, H5P_DEFAULT, H5R_OBJECT, &refs[i]));
                if (target.id >= 0) {
                    nodes[i] = inspect_obj_unlocked(target.id, "");
                }
            }
        }
        return nodes;
    }

    nb::list read_ref_slice(
        const std::string& path, const std::vector<size_t>& starts,
        const std::vector<size_t>& counts, const std::vector<size_t>& steps
    ) {
        auto nodes = read_refs(path, starts, counts, steps);
        nb::list result;
        for (const auto& node : nodes) result.append(to_py_node_result(node));
        return result;
    }

    std::vector<std::string> read_char_rows(const std::string& path) {
        ensure_open();
        std::vector<std::string> rows_out;
        {
            nb::gil_scoped_release release;
            std::lock_guard<std::mutex> lock(hdf5_mutex());
            if (file_id_ < 0) {
                throw std::runtime_error("I/O operation on closed MatFile");
            }
            H5ObjGuard dset(H5Oopen(file_id_, path.c_str(), H5P_DEFAULT));
            if (dset.id < 0 || H5Iget_type(dset.id) != H5I_DATASET) {
                throw std::runtime_error("HDF5 char dataset not found: " + path);
            }
            H5SpaceGuard sp(H5Dget_space(dset.id));
            int rank = H5Sget_simple_extent_ndims(sp.id);
            if (rank <= 0) {
                return rows_out;
            }
            std::vector<hsize_t> h5_dims(static_cast<size_t>(rank));
            H5Sget_simple_extent_dims(sp.id, h5_dims.data(), nullptr);
            size_t nrows = (rank >= 2) ? static_cast<size_t>(h5_dims[static_cast<size_t>(rank - 1)]) : 1;
            size_t ncols = (rank >= 2) ? static_cast<size_t>(h5_dims[static_cast<size_t>(rank - 2)]) : static_cast<size_t>(h5_dims[0]);
            size_t total = nrows * ncols;
            if (total == 0) {
                return rows_out;
            }
            H5TypeGuard ft(H5Dget_type(dset.id));
            size_t unit = H5Tget_size(ft.id);
            if (unit != 1 && unit != 2 && unit != 4) {
                unit = 2;
            }
            hid_t mtype_id = (unit == 2) ? H5T_NATIVE_UINT16 : (unit == 4 ? H5T_NATIVE_UINT32 : H5T_NATIVE_UINT8);
            std::vector<unsigned char> buf(total * unit);
            if (H5Dread(dset.id, mtype_id, H5S_ALL, H5S_ALL, H5P_DEFAULT, buf.data()) < 0) {
                throw std::runtime_error("H5Dread char failed for: " + path);
            }
            rows_out.reserve(nrows);
            std::vector<unsigned char> row_buf(ncols * unit);
            for (size_t r = 0; r < nrows; ++r) {
                for (size_t c = 0; c < ncols; ++c) {
                    size_t src_idx = c * nrows + r;
                    std::memcpy(row_buf.data() + c * unit, buf.data() + src_idx * unit, unit);
                }
                rows_out.push_back(decode_char_buffer(row_buf.data(), ncols, unit));
            }
        }
        return rows_out;
    }

private:
    void ensure_open() const {
        if (file_id_ < 0) {
            throw nb::value_error("I/O operation on closed MatFile");
        }
    }

    void close_no_gil_check() noexcept {
        std::lock_guard<std::mutex> lock(hdf5_mutex());
        if (file_id_ >= 0) {
            H5Fclose(file_id_);
            file_id_ = H5I_INVALID_HID;
        }
    }

    std::string path_;
    hid_t file_id_ = H5I_INVALID_HID;
};

}  // namespace

std::string detect_mat_version(const std::string& path) {
    if (is_mat73_file(path)) {
        return "7.3";
    }
    nb::gil_scoped_release release;
    std::FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) {
        throw std::runtime_error("Failed to open MAT file: " + path);
    }
    char hdr[128] = {};
    size_t n = std::fread(hdr, 1, sizeof(hdr), fp);
    std::fclose(fp);
    std::string_view sv(hdr, n);
    if (sv.find("MATLAB 5.0") != std::string_view::npos) {
        return "5";
    }
    MatFilePtr matfp(Mat_Open(path.c_str(), MAT_ACC_RDONLY));
    if (!matfp) {
        throw std::runtime_error("Failed to open MAT file: " + path);
    }
    mat_ft ver = Mat_GetVersion(matfp.get());
    if (ver == MAT_FT_MAT73) return "7.3";
    if (ver == MAT_FT_MAT4) return "4";
    return "5";
}

void register_lazy_bindings(nb::module_& m) {
    nb::class_<Hdf5LazyFile>(m, "_Hdf5LazyFile")
        .def(nb::init<const std::string&>(), nb::arg("path"))
        .def("is_open", &Hdf5LazyFile::is_open)
        .def("close", &Hdf5LazyFile::close)
        .def("list_group", &Hdf5LazyFile::list_group, nb::arg("path") = "/")
        .def("get_node", &Hdf5LazyFile::get_node, nb::arg("path"))
        .def(
            "read_slice",
            &Hdf5LazyFile::read_slice,
            nb::arg("path"),
            nb::arg("starts"),
            nb::arg("counts"),
            nb::arg("steps")
        )
        .def(
            "read_ref_item",
            &Hdf5LazyFile::read_ref_item,
            nb::arg("path"),
            nb::arg("matlab_indices")
        )
        .def("read_ref_slice", &Hdf5LazyFile::read_ref_slice,
             nb::arg("path"), nb::arg("starts"), nb::arg("counts"), nb::arg("steps"))
        .def("read_char_rows", &Hdf5LazyFile::read_char_rows, nb::arg("path"));

    m.def("_detect_mat_version", &detect_mat_version, nb::arg("path"));
    m.def("_mat_create", &create_empty_mat, nb::arg("filename"), nb::arg("format") = "5");
    m.def(
        "_mat_write_var",
        &write_var_to_mat,
        nb::arg("filename"),
        nb::arg("var_name"),
        nb::arg("value"),
        nb::arg("do_compression") = true,
        nb::arg("oned_as") = "row"
    );
    m.def("_mat_delete_var", &delete_var_from_mat, nb::arg("filename"), nb::arg("var_name"));
}

}  // namespace pymatio
