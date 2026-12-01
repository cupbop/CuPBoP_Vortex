#include <cuda_runtime.h>
#include <cuda_pipeline.h>
#include <cooperative_groups.h>
#include <cuda/barrier>
__global__ void kernel(int *p) {
  __shared__ int tile;
  if (threadIdx.x == 0) {
    __pipeline_memcpy_async(&tile, p, sizeof(tile));
    __pipeline_commit();
    __pipeline_wait_prior(0);
  }
  cooperative_groups::this_thread_block().sync();
  *p = tile;
}
void launch(int *p) { kernel<<<1,1>>>(p); }
