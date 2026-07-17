// gate_probe.cpp — fixed instantiation surface for the G1 codegen gate.
//
// Instantiates the full VMM merge machinery (capped drive-all, allocating
// overload, streaming pull) for the lane types we ship, so two compiles of
// this TU under identical flags are directly comparable fingerprints.
// Compile-only (-c); never linked or run.
#include "VMM.hpp"

#include <cstdint>

template <class T>
void probe(VMM::Runs<T>& runs, T* dst, std::size_t chunk) {
    VMM::merge(runs, dst);                    // capped cached drive-all
    std::vector<T> owned = VMM::merge(runs);  // allocating overload
    VMM::Stream<T> s = VMM::StreamW(runs, chunk);
    while (s) (void)s.pull(dst);
    dst[0] = owned.empty() ? T{} : owned[0];  // keep `owned` observable
}

template void probe<int32_t>(VMM::Runs<int32_t>&, int32_t*, std::size_t);
template void probe<int64_t>(VMM::Runs<int64_t>&, int64_t*, std::size_t);
template void probe<float>(VMM::Runs<float>&, float*, std::size_t);
template void probe<double>(VMM::Runs<double>&, double*, std::size_t);
