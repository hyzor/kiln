# Kiln — Handbook

Decisions and findings that matter later, a few lines each: what, why, and what it supersedes. Append-only; AGENTS.md says what belongs here.

Kiln was developed in [hyzor/taw](https://github.com/hyzor/taw) until 2027-01-02. Entries named A-, F- or G-, which the code cites, are in
[Taw's handbook](https://github.com/hyzor/taw/blob/main/docs/HANDBOOK.md) and still hold unless an entry here supersedes them.

## K-001 · 2027-01-02 · Kiln leads, in its own repository
**Decision (user):** Kiln is a project of its own, driven by visual demos that live in `demos/`. Taw takes it as a submodule at a pinned commit and stays a
first-class game on it. Supersedes A-116, which kept Kiln in Taw until a second project changed it: the demos do.
**Price, accepted:** a change to both is two PRs, this repository's first.
**Merge commits only, here:** Taw pins a commit that must be on this repository's `main`. A squash or rebase would change the hash of a commit that Taw
was tried with on a branch.

## K-002 · 2027-01-02 · Parts are static libraries chosen at build time
**Decision:** `kiln::core` and `kiln::render` are always built; `physics`, `audio`, `ui` and `debug_ui` can be off, and then the libraries only they need aren't
downloaded. `kiln::kiln` is all of them. Turned down: plugins and virtual interfaces, which cost in hot paths for a choice nobody makes at run time.
**Limit:** 64 KB demos are out of reach: SDL, the Vulkan setup and the C++ runtime are over 1 MB compressed (PERF.md).

## K-003 · 2027-01-02 · The render graph works barriers out while recording
**Decision:** `RenderGraph` keeps each image's state (layout, last write, reads since) across frames; a pass names how it uses its images, and the graph records
the barriers just before it. Which passes run differs from frame to frame, so a graph compiled ahead would need a version for each combination.
The renderer's calls stay; turned down: passes as callbacks, which would rewrite how programs draw to gain reordering that nothing needs yet.
**Limits, on purpose:** whole images only, no buffers, no memory shared between images (only 2 of about 115 MB at 1080p could be today), one queue.
