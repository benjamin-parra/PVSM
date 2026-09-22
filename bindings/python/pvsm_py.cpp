// pvsm_py.cpp — minimal pybind11 binding for PVSM::sort (experimental).
//
//   import pvsm
//   b = pvsm.sorted(a)      # returns a new array; `a` is scratched (block sort runs in it)
//   pvsm.sort(a)            # in place (sorted() + one memcpy back)
//   pvsm.sorted(a, B=16)    # explicit bucket count, power of two in [4, 512]; 0 = auto
//   pvsm.sorted(a, out=o)   # write into `o` (same dtype and length, C-contiguous, writeable,
//                           # not overlapping `a`); returns `o`. Lets callers pre-touch the output.
//
// Accepts any C-contiguous 1-D NumPy array of a supported dtype. GIL released while sorting.
#include <pybind11/pybind11.h>
#include <pybind11/numpy.h>
#include <pybind11/stl.h>
#include <cstdint>
#include <cstring>
#include <optional>
#include "PVSM.hpp"

namespace py = pybind11;

namespace {

template <class T>
void run(T* in, T* out, size_t n, long B) {
    switch (B) {
        case 0:   PVSM::sort<T>(in, out, n); break;
        case 4:   PVSM::sort<4, T>(in, out, n); break;
        case 8:   PVSM::sort<8, T>(in, out, n); break;
        case 16:  PVSM::sort<16, T>(in, out, n); break;
        case 32:  PVSM::sort<32, T>(in, out, n); break;
        case 64:  PVSM::sort<64, T>(in, out, n); break;
        case 128: PVSM::sort<128, T>(in, out, n); break;
        case 256: PVSM::sort<256, T>(in, out, n); break;
        case 512: PVSM::sort<512, T>(in, out, n); break;
        default:  throw py::value_error("B must be a power of two in [4, 512], or 0 for auto");
    }
}

template <class T>
bool tryType(py::array& a, py::array& out, long B) {
    if (!a.dtype().is(py::dtype::of<T>())) return false;
    auto* in = static_cast<T*>(a.mutable_data());
    auto* o  = static_cast<T*>(out.mutable_data());
    const size_t n = static_cast<size_t>(a.size());
    py::gil_scoped_release nogil;
    run<T>(in, o, n, B);
    return true;
}

py::array sorted(py::array a, long B, std::optional<py::array> outArg) {
    if (a.ndim() != 1 || !(a.flags() & py::array::c_style) || !a.writeable())
        throw py::value_error("expected a writeable, C-contiguous 1-D array");
    py::array out;
    if (outArg) {
        out = *outArg;
        if (!out.dtype().is(a.dtype()))
            throw py::type_error("out: dtype " + py::str(out.dtype()).cast<std::string>()
                                 + " does not match input dtype " + py::str(a.dtype()).cast<std::string>());
        if (out.ndim() != 1 || out.shape(0) != a.shape(0))
            throw py::value_error("out: must be 1-D with the same length as the input");
        if (!(out.flags() & py::array::c_style) || !out.writeable())
            throw py::value_error("out: must be writeable and C-contiguous");
        const auto* ab = static_cast<const char*>(a.data());
        const auto* ob = static_cast<const char*>(out.data());
        if (a.size() > 0 && ob < ab + a.nbytes() && ab < ob + out.nbytes())
            throw py::value_error("out: must not overlap the input");
    } else {
        out = py::array(a.dtype(), a.shape(0));
    }
    const bool ok = tryType<int8_t>(a, out, B) || tryType<uint8_t>(a, out, B)
        || tryType<int16_t>(a, out, B) || tryType<uint16_t>(a, out, B)
        || tryType<int32_t>(a, out, B) || tryType<uint32_t>(a, out, B)
        || tryType<int64_t>(a, out, B) || tryType<uint64_t>(a, out, B)
        || tryType<float>(a, out, B)   || tryType<double>(a, out, B);
    if (!ok) throw py::type_error("unsupported dtype: " + py::str(a.dtype()).cast<std::string>());
    return out;
}

void sort(py::array a, long B) {
    py::array out = sorted(a, B, std::nullopt);
    std::memcpy(a.mutable_data(), out.data(), static_cast<size_t>(a.nbytes()));
}

}  // namespace

PYBIND11_MODULE(pvsm, m) {
    m.doc() = "PVSM parallel vectorized sort (experimental binding)";
    m.def("sorted", &sorted, py::arg("a"), py::arg("B") = 0, py::arg("out") = py::none(),
          "Sort into a new array (or into `out` if given, which is returned). `a` is scratched. "
          "B: bucket count (0 = auto). out: same dtype/length, C-contiguous, writeable, not overlapping `a`.");
    m.def("sort", &sort, py::arg("a"), py::arg("B") = 0,
          "Sort in place (sorted() + copy back). B: bucket count (0 = auto).");
}
