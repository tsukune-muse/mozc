cmake_minimum_required(VERSION 3.20)
project(mozc-ai-helper CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# llama.cpp: production Windows build uses the official CUDA configuration
# (see .github/workflows/helper-build.yml):
#   -DGGML_CUDA=ON -DCMAKE_CUDA_ARCHITECTURES=120 (Blackwell / RTX 5070 Ti)
# with CUDA 12.8+. The VM build is CPU-only (no GPU in the VM) and is used
# for the step 5.5 protocol/state-machine integration checks only.
set(LLAMA_CPP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/llama.cpp"
    CACHE PATH "llama.cpp source tree")
set(LLAMA_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_SERVER OFF CACHE BOOL "" FORCE)
add_subdirectory(${LLAMA_CPP_DIR} llama.cpp)

add_executable(mozc-ai-helper src/main.cc)
target_link_libraries(mozc-ai-helper PRIVATE llama)
