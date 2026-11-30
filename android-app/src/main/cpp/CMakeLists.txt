cmake_minimum_required(VERSION 3.22)
project(androwin LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Native AndroWIN engine: JNI bridge + QEMU lifecycle controller.
# The QEMU libraries themselves are produced by scripts/build-qemu.sh and
# imported here once the engine package is available.
add_library(androwin SHARED
    jni_bridge.cpp
    qemu_controller.cpp
    hardware_probe.cpp
    vm_config.cpp
    qmp_client.cpp
    iso_inspector.cpp
    rfb_client.cpp
    sha256.cpp
    manifest_verifier.cpp
    input_bridge.cpp
    perf_sampler.cpp
    vm_snapshot.cpp
    audio_pipe.cpp
    diagnostics.cpp
)

target_compile_options(androwin PRIVATE -Wall -Wextra -fvisibility=hidden)

find_library(log-lib log)
target_link_libraries(androwin ${log-lib})

# When the cross-compiled QEMU engine is staged (see native-engine/README.md),
# link it in here:
# add_library(qemu_engine STATIC IMPORTED)
# set_target_properties(qemu_engine PROPERTIES
#     IMPORTED_LOCATION ${CMAKE_SOURCE_DIR}/../../../native-engine/out/arm64-v8a/libqemu_engine.a)
# target_link_libraries(androwin qemu_engine)
