# Deferred bugs

Minor review findings deferred instead of starting a review round (AGENTS.md). One line each: what is wrong and where it was found. Delete the line in
the PR that fixes it.

- [ ] The toggle key can't close the debug panel while an ImGui text field has keyboard capture: reserve the toggle key before capture
  ([taw #102](https://github.com/hyzor/taw/pull/102#discussion_r4984211767)).
- [ ] A failed ImGui Vulkan device-object creation or descriptor allocation doesn't fail `DebugUi::create`
  ([taw #102](https://github.com/hyzor/taw/pull/102#discussion_r4984211771),
  [taw #104](https://github.com/hyzor/taw/pull/104#discussion_r4985201733)).
- [ ] The ImGui pipeline isn't rebuilt when the swapchain format changes
  ([taw #102](https://github.com/hyzor/taw/pull/102#discussion_r4984211776)).
- [ ] SDL text input stays on when the panel closes mid-entry
  ([taw #102](https://github.com/hyzor/taw/pull/102#discussion_r4984396858)).
- [ ] Mouse-button releases aren't forwarded to ImGui while the panel is closed (a drag released after the toggle key sticks)
  ([taw #105](https://github.com/hyzor/taw/pull/105#discussion_r4985206835)).
- [ ] After a failed atlas build at one size, `rebuild_atlas` never retries that size
  ([taw #103](https://github.com/hyzor/taw/pull/103#discussion_r4985208207)).
- [ ] Invalid UTF-8 isn't rejected before a glyph is picked
  ([taw #105](https://github.com/hyzor/taw/pull/105#discussion_r4985206841)).
- [ ] The pointer's self test pushes SDL events from `tests/debug_ui.cpp`; platform APIs belong in
  `src/platform/` ([taw #127](https://github.com/hyzor/taw/pull/127#pullrequestreview-6451502649)).
- [ ] A particle flying towards or away from the camera isn't drawn as a streak: `particle.vert` leaves out its depth motion
  ([taw #202](https://github.com/hyzor/taw/pull/202#discussion_r5114664566)).
- [ ] A moved-from `ParticleSystem` keeps its capacity, so using it again would allocate
  ([taw #202](https://github.com/hyzor/taw/pull/202#discussion_r5114664571)).
