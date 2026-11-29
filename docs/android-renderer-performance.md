# Android renderer performance migration

Reference: hakuX (rfandango/hakuX), hw/xbox/hle/vk/draw.c, commit a7cdb5a975e31730d488c47f6f10440b16c1e6f4. This implementation independently adapts the recorded-state idea to ngbrecomp's existing pipeline and descriptor layouts.

Phase 1: eliminate repeated pipeline, full descriptor set, viewport, scissor, blend constant and stencil-reference commands within a rendering pass and identical pipeline. Invalidate at all rendering-pass and command-buffer starts, including helper draws. Keep depth bias, line width and vertex/index binds unchanged. The fallback descriptor-pool path benefits as well when the entire descriptor state is identical.

A/B: set NGB_D3D_STATE_CACHE=0 in env.txt to restore the old recording path; NGB_D3D_STATS=1 reports emitted/elided calls, GPU time and waits, and NV2A_PACE_LOG=1 reports render batches. Compare the same scene, settings and driver with warmed shader caches. Verify visuals, including shadows, bloom, quick menus and cutscenes. No device benchmark yet.

Next phases: cache/reuse immutable geometry, then evaluate AHardwareBuffer-backed guest RAM with explicit CPU/GPU lifetime and coherency guards. Descriptor indexing, lock-free command queue and PFIFO synchronization changes are separate work; they are not enabled by this patch.

Phase 2: reuse previously staged vertex/index ranges when nv2a_dirty_stamp proves they have not changed and the ring epoch matches. This is not AHardwareBuffer zero-copy: it is a bounded staging reuse cache. Untracked RAM, hot pages, generated arrays, and small ranges still take the old copy path. Reserve the whole draw's worst-case space before uploading to prevent a mid-draw ring wrap invalidating geometry offsets. NGB_D3D_GEOMETRY_CACHE=0 disables reuse; NGB_D3D_STATS=1 reports copied/reused MiB. Test 4 KB and 16 KB host pages (the existing dirty tracker is disabled on 16 KB).