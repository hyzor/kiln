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
| 2027-01-02 | `minimal`, SDL without render, GPU and camera | 3,741,888 | 1,147,548 | what is built now |
