#!/usr/bin/env bash
# Build tools/e2e-compare.cpp, the one-image cross-card detection comparison.
#
# NOT a CMake target, deliberately: every backend's include path, library and
# RPATH is wired to the `mb-benchmark` target by name, and adding a second one
# would mean maintaining ~80 lines of that twice. This reads the SAME values
# back out of the configured cache, so the driver and the app are always built
# against the same SDKs -- re-run `cmake -S . -B build` first if you have
# changed anything.
#
# Needs glibmm because the driver calls Glib::init(): a headless driver that
# does not is a different process from the GUI in the one way that has already
# cost eleven days (see CLAUDE.md, the GTK locale).
set -euo pipefail
cd "$(dirname "$0")/.."

CACHE=build/CMakeCache.txt
[[ -f $CACHE ]] || { echo "configure first: cmake -S . -B build" >&2; exit 1; }
cv() { grep -m1 "^$1:" "$CACHE" | cut -d= -f2- || true; }

SRC=(tools/e2e-compare.cpp src/Catalog.cpp src/Bench.cpp src/bench_runners.cpp
     src/frame_source.cpp src/postprocess_yolo.cpp src/postprocess_scrfd.cpp)
DEF=() INC=(-Isrc) LIB=() RPATH=()

HAILO_LIB=$(cv HAILORT_LIB)
if [[ -n $HAILO_LIB ]]; then
  SRC+=(src/bench_hailo.cpp); DEF+=(-DMB_HAVE_HAILO=1)
  INC+=("-I$(cv HAILORT_INC)"); LIB+=("$HAILO_LIB")
fi
DX_LIB=$(cv DXRT_LIBRARY)
if [[ -n $DX_LIB ]]; then
  SRC+=(src/bench_deepx.cpp); DEF+=(-DMB_HAVE_DEEPX=1)
  INC+=(-I/usr/local/include); LIB+=("$DX_LIB")
fi
# SAKURA_DIR is a plain CMake variable, not a cache entry, so it is derived
# here the same way CMakeLists.txt derives it rather than read back.
SAK_DIR=${MB_SAKURA_DIR:-$HOME/mb-edgeai/EdgeCortix_Sakura_II/x86_64_pkg/mera_package}
SAK_INC="$SAK_DIR/examples/cpp_runtime/include"
SAK_LIBDIR=$(ls -d "$SAK_DIR"/install_mera/mera-env/lib/python*/site-packages/mera2 2>/dev/null | head -1)
if [[ -f $SAK_INC/mera_runtime.h && -n $SAK_LIBDIR ]]; then
  SRC+=(src/bench_sakura.cpp); DEF+=(-DMB_HAVE_SAKURA=1)
  INC+=("-I$SAK_INC")
  LIB+=("$SAK_LIBDIR/libmera2_runtime.so" "$SAK_LIBDIR/libmera2_plan_io.so")
  # The MERA libs resolve their siblings out of the venv at load time, so the
  # directories have to be in RPATH or this links and dies at dlopen.
  for d in "$SAK_DIR"/install_mera/mera-env/lib/python*/site-packages/{mera2,mera/mera2libs,tvm}; do
    [[ -d $d ]] && RPATH+=("$d")
  done
fi

# Optional decoders, same gates the app uses.
pkg-config --exists libjpeg && { DEF+=(-DMB_HAVE_JPEG=1); LIB+=($(pkg-config --libs libjpeg)); }
pkg-config --exists opencv4 && { DEF+=(-DMB_HAVE_OPENCV=1)
                                 INC+=($(pkg-config --cflags opencv4))
                                 LIB+=($(pkg-config --libs opencv4)); }

GLIB_CFLAGS=$(pkg-config --cflags glibmm-2.68 2>/dev/null || pkg-config --cflags glibmm-2.4)
GLIB_LIBS=$(pkg-config --libs glibmm-2.68 2>/dev/null || pkg-config --libs glibmm-2.4)

RP=""
[[ ${#RPATH[@]} -gt 0 ]] && RP="-Wl,-rpath,$(IFS=:; echo "${RPATH[*]}")"

set -x
g++ -std=c++17 -O2 -o build/e2e-compare "${SRC[@]}" \
    "${INC[@]}" $GLIB_CFLAGS "${DEF[@]}" \
    "${LIB[@]}" $GLIB_LIBS $RP -lpthread -ldl
