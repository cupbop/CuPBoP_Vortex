// Driver-host fixture adapter for the pretranslated CuPBoP module in this
// regression directory. Memory, copies, launches and readback all use SimX.
#pragma once
#include <cuda_runtime_api.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <stdexcept>
#include <utility>
#include <vector>

extern "C" cudaError_t cudaLaunchKernel_vortex(const char *, dim3, dim3, void **,
                                              size_t, cudaStream_t, int);
struct SimxKernel {
    std::string name;
    std::vector<size_t> sizes;
};
using CUfunction = SimxKernel *;
using CUdeviceptr = void *;
class CuDriverSession {
    SimxKernel kernel;
public:
    CUfunction loadKernel(const char *image, const char *name) {
        if (std::string(image) != "kernel.vxbin" || !std::ifstream(image))
            throw std::runtime_error("expected the translated kernel.vxbin");
        std::ifstream meta("fixture-args.txt");
        std::string symbol;
        size_t count;
        while (meta >> symbol >> count) {
            std::vector<size_t> sizes(count);
            for (auto &size : sizes)
                if (!(meta >> size)) throw std::runtime_error("invalid fixture argument table");
            if (symbol == name) {
                kernel = {symbol, std::move(sizes)};
                return &kernel;
            }
        }
        throw std::runtime_error(std::string("missing lifted kernel: ") + name);
    }
};

inline void checkCu(cudaError_t status, const char *expr, const char *file, int line) {
    if (status != cudaSuccess) {
        std::cerr << file << ':' << line << ": " << expr << " returned " << int(status) << '\n';
        std::exit(EXIT_FAILURE);
    }
}
#define CUCHK(expr) checkCu((expr), #expr, __FILE__, __LINE__)
inline auto cuMemAlloc(CUdeviceptr *p, size_t n) { return cudaMalloc(p, n); }
inline auto cuMemFree(CUdeviceptr p) { return cudaFree(p); }
inline auto cuMemsetD8(CUdeviceptr p, unsigned char val, size_t n) { return cudaMemset(p, val, n); }
inline auto cuMemcpyHtoD(CUdeviceptr p, const void *src, size_t n) {
    return cudaMemcpy(p, src, n, cudaMemcpyHostToDevice);
}
inline auto cuMemcpyDtoH(void *dst, CUdeviceptr p, size_t n) {
    return cudaMemcpy(dst, p, n, cudaMemcpyDeviceToHost);
}
inline auto cuCtxSynchronize() { return cudaDeviceSynchronize(); }
inline auto cuLaunchKernel(CUfunction fn, unsigned gx, unsigned gy, unsigned gz,
                           unsigned bx, unsigned by, unsigned bz, unsigned shared,
                           cudaStream_t stream, void **params, void **extra) {
    if (extra || stream) return cudaErrorNotSupported;
    // The CuPBoP scalar launch ABI reads a full 64-bit slot. CUDA driver
    // fixtures supply pointers to objects of the original parameter size.
    std::vector<std::vector<uint64_t>> storage(fn->sizes.size());
    std::vector<void *> args;
    for (size_t i = 0; i < fn->sizes.size(); ++i) {
        storage[i].resize((fn->sizes[i] + 7) / 8);
        std::memcpy(storage[i].data(), params[i], fn->sizes[i]);
        args.push_back(storage[i].data());
    }
    return cudaLaunchKernel_vortex(fn->name.c_str(), {gx,gy,gz}, {bx,by,bz},
                                   args.data(), shared, stream, args.size());
}
