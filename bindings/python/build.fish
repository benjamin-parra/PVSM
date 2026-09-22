#!/usr/bin/env fish
# build.fish — builds the pvsm Python extension next to this script (pybind11, no pip).
#   fish bindings/python/build.fish
# Env: CPUINFO_PREFIX (default ~/Proyectos/winbuild/inst-linux), CXX (default g++)
set here (dirname (status filename))
set root (realpath $here/../..)
set -q CPUINFO_PREFIX; or set CPUINFO_PREFIX $HOME/Proyectos/winbuild/inst-linux-pic
set -q CXX; or set CXX g++
set suffix (python3-config --extension-suffix)
set inc (python3 -m pybind11 --includes | string split ' ')

$CXX -std=c++23 -O3 -march=native -fopenmp -shared -fPIC -fvisibility=hidden -w -fpermissive \
    $inc -I$root/include -I$CPUINFO_PREFIX/include \
    $here/pvsm_py.cpp -o $here/pvsm$suffix \
    -lhwy_contrib -lhwy $CPUINFO_PREFIX/lib/libcpuinfo.a -lpthread
and echo "built $here/pvsm$suffix"
