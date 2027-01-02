# Kiln — Measurements

One row for each measurement, with the date, the commit or PR, the machine and the settings. GPU times of the passes up to 2027-01-02 were measured in Taw:
[its PERF.md](https://github.com/hyzor/taw/blob/main/docs/PERF.md).

## Program size

Arch Linux x86-64, clang 23.1.7, Release with LTO, `strip -s`, then `xz -9e`. Without shaders and fonts. The `minimal` rows are [hyzor/taw#206](https://github.com/hyzor/taw/pull/206) (the first with
only SDL's audio off); the first row is the Release build that was there before it, on a commit that wasn't noted.

| Date | Program | Stripped | Compressed | Notes |
|---|---|---|---|---|
| 2027-01-02 | `falling-boxes`, before the split | 5,544,096 | 1,749,612 | every part |
| 2027-01-02 | `minimal` | 4,379,976 | 1,335,076 | core and render only; its 20 shaders: 189,756, compressed 34,300 |
| 2027-01-02 | `minimal`, SDL without render, GPU and camera | 3,741,888 | 1,147,548 | |
| 2027-01-02 | `minimal`, with the render graph | 3,744,288 | 1,150,060 | step 1, 1.1 and 1.2 |
| 2027-01-02 | `minimal`, every pass on the render graph | 3,745,056 | 1,150,944 | step 1, 1.3 |
| 2027-01-02 | `minimal`, with the feature switches | 3,758,064 | 1,153,692 | step 2, 2.1 |

## What a renderer creates

`minimal` at 1280x720, Release, TAA off, Radeon 780M; GPU memory as allocated once the renderer exists.

| Date | Features | Pipelines | Allocations | GPU memory |
|---|---|---|---|---|
| 2027-01-02 | all, as before the switches | 13 | 25 | 88.5 MiB |
| 2027-01-02 | meshes, sky and shadows: what `minimal` uses | 9 | 12 | 66.3 MiB |
| 2027-01-02 | none: what a raymarched scene starts from | 1 | 4 | 11.4 MiB |

## GPU time

| Date | What | Machine and settings | Before | After | Notes |
|---|---|---|---|---|---|
| 2027-01-02 | The passes after the scene on the render graph | Radeon 780M, RADV 26.3; Taw's `--benchmark`, Release, 1920x1080 | 12.067 ms | 12.077 ms | Mean GPU time of its six views, 4 runs each in the order old, new, new, old, new, old, old, new after one run to warm up. A first try, always old before new, showed +2.2 %: the laptop was still warming up |
| 2027-01-02 | The passes up to the scene on it too | as above; before: Kiln without the graph | 12.289 ms | 12.308 ms | 2 runs each: old, new, new, old after one to warm up. The transparent pass with its scene copy: 0.751 to 0.770 ms, perhaps because the depth copy now has the attachment usage its layout requires |
