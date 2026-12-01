"""Emit one Hopper warp's wide FP64 MMA on the input's register fragments."""
import argparse


def module(k):
    nargs = 3 * (k // 4) + 4
    result = "{ double, double, double, double }"
    intrinsic = f"llvm.nvvm.mma.m16n8k{k}.row.col.f64"
    lines = [
        'target triple = "nvptx64-nvidia-cuda"',
        'declare i32 @llvm.nvvm.read.ptx.sreg.tid.x()',
        f'declare {result} @{intrinsic}(' + ', '.join(['double'] * nargs) + ')',
        'define ptx_kernel void @f64mma(ptr %in, ptr %out) {',
        '  %lane = call i32 @llvm.nvvm.read.ptx.sreg.tid.x()',
        '  %inbase = mul i32 %lane, 16',
        '  %outbase = mul i32 %lane, 4',
    ]
    for i in range(nargs):
        lines += [
            f'  %i{i} = add i32 %inbase, {i}',
            f'  %a{i} = getelementptr double, ptr %in, i32 %i{i}',
            f'  %v{i} = load double, ptr %a{i}, align 8',
        ]
    args = ', '.join(f'double %v{i}' for i in range(nargs))
    lines.append(f'  %r = call {result} @{intrinsic}({args})')
    for i in range(4):
        lines += [
            f'  %d{i} = extractvalue {result} %r, {i}',
            f'  %j{i} = add i32 %outbase, {i}',
            f'  %o{i} = getelementptr double, ptr %out, i32 %j{i}',
            f'  store double %d{i}, ptr %o{i}, align 8',
        ]
    return '\n'.join(lines + ['  ret void', '}'])


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('k', type=int, choices=(4, 8, 16))
    print(module(parser.parse_args().k))
