#include <cuda_runtime.h>
#include <cstdio>
#include <cstdlib>

// The same host verifies all three native Hopper K fragment widths.
#ifndef HOPPER_MMA_K
#define HOPPER_MMA_K 16
#endif
extern "C" __global__ void f64mma(const double *fragments, double *output) {
#if defined(__CUDA_ARCH__) && __CUDA_ARCH__ >= 900
  const double *v = fragments + threadIdx.x * 16;
  double *d = output + threadIdx.x * 4;
#if HOPPER_MMA_K == 4
  asm volatile(
      "mma.sync.aligned.m16n8k4.row.col.f64.f64.f64.f64 "
      "{%0,%1,%2,%3},{%4,%5},{%6},{%7,%8,%9,%10};"
      : "=d"(d[0]), "=d"(d[1]), "=d"(d[2]), "=d"(d[3])
      : "d"(v[0]), "d"(v[1]), "d"(v[2]), "d"(v[3]), "d"(v[4]), "d"(v[5]), "d"(v[6]));
#elif HOPPER_MMA_K == 8
  asm volatile(
      "mma.sync.aligned.m16n8k8.row.col.f64.f64.f64.f64 "
      "{%0,%1,%2,%3},{%4,%5,%6,%7},{%8,%9},{%10,%11,%12,%13};"
      : "=d"(d[0]), "=d"(d[1]), "=d"(d[2]), "=d"(d[3])
      : "d"(v[0]), "d"(v[1]), "d"(v[2]), "d"(v[3]), "d"(v[4]), "d"(v[5]), "d"(v[6]),
        "d"(v[7]), "d"(v[8]), "d"(v[9]));
#elif HOPPER_MMA_K == 16
  asm volatile(
      "mma.sync.aligned.m16n8k16.row.col.f64.f64.f64.f64 "
      "{%0,%1,%2,%3},{%4,%5,%6,%7,%8,%9,%10,%11},{%12,%13,%14,%15},{%16,%17,%18,%19};"
      : "=d"(d[0]), "=d"(d[1]), "=d"(d[2]), "=d"(d[3])
      : "d"(v[0]), "d"(v[1]), "d"(v[2]), "d"(v[3]), "d"(v[4]), "d"(v[5]), "d"(v[6]), "d"(v[7]),
        "d"(v[8]), "d"(v[9]), "d"(v[10]), "d"(v[11]), "d"(v[12]), "d"(v[13]), "d"(v[14]), "d"(v[15]));
#else
#error "Unsupported Hopper FP64 MMA K"
#endif
#endif
}

#define CUDA_OK(call) do { if ((call) != cudaSuccess) { std::fprintf(stderr, "%s failed\n", #call); return 1; } } while (0)

int main(int argc, char **argv) {
  const int k = argc == 2 ? std::atoi(argv[1]) : 0;
  if (k != 4 && k != 8 && k != 16) return 2;
  double a[16][16], b[16][8], c[16][8], expected[16][8];
  for (int i = 0; i < 16; ++i) {
    for (int j = 0; j < 16; ++j)
      a[i][j] = (((i + 3) * (j + 5) + i * 2 + j) % 23 - 11) / 4.0;
    for (int j = 0; j < 8; ++j) {
      b[i][j] = (((i + 2) * (j + 3) + j * 5 - i + 23) % 19 - 9) / 8.0;
      c[i][j] = (i * 8 + j - 63) / 16.0;
    }
  }
  for (int i = 0; i < 16; ++i)
    for (int j = 0; j < 8; ++j) {
      expected[i][j] = c[i][j];
      for (int p = 0; p < k; ++p) expected[i][j] += a[i][p] * b[p][j];
    }

  double fragments[32][16] = {}, observed[32 * 4 + 32];
  for (int lane = 0; lane < 32; ++lane) {
    int reg = 0;
    for (int p = 0; p < k; p += 4)
      for (int h = 0; h < 2; ++h)
        fragments[lane][reg++] = a[(lane / 4) + h * 8][(lane % 4) + p];
    for (int p = 0; p < k; p += 4)
      fragments[lane][reg++] = b[(lane % 4) + p][lane / 4];
    for (int i = 0; i < 4; ++i)
      fragments[lane][reg++] = c[(lane / 4) + (i / 2) * 8][(lane % 4) * 2 + i % 2];
  }
  constexpr double poison = -1234567.0;
  for (double &x : observed) x = poison;
  double *in, *out;
  CUDA_OK(cudaMalloc(&in, sizeof(fragments)));
  CUDA_OK(cudaMalloc(&out, sizeof(observed)));
  CUDA_OK(cudaMemcpy(in, fragments, sizeof(fragments), cudaMemcpyHostToDevice));
  CUDA_OK(cudaMemcpy(out, observed, sizeof(observed), cudaMemcpyHostToDevice));
  f64mma<<<1, 32>>>(in, out);
  CUDA_OK(cudaGetLastError());
  CUDA_OK(cudaDeviceSynchronize());
  CUDA_OK(cudaMemcpy(observed, out, sizeof(observed), cudaMemcpyDeviceToHost));
  CUDA_OK(cudaFree(in));
  CUDA_OK(cudaFree(out));
  for (int lane = 0; lane < 32; ++lane)
    for (int i = 0; i < 4; ++i) {
      const int row = lane / 4 + 8 * (i / 2), col = 2 * (lane % 4) + i % 2;
      if (observed[4 * lane + i] != expected[row][col]) {
        std::fprintf(stderr, "D[%d,%d] expected %.17g observed %.17g\n", row, col, expected[row][col], observed[4 * lane + i]);
        return 1;
      }
    }
  for (int i = 128; i < 160; ++i) if (observed[i] != poison) return 1;
  std::printf("PASSED! K=%d D=128/128 guard=32/32\n", k);
  return 0;
}
