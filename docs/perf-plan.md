# RE4 on shadPS4 / macOS — performance plan (2026-12-02)

Two separate gameplay costs, measured on `build-gfx8`:

## A. Steady per-draw cost (do first)
Sample `logs/sample-gfx8dbg-steady.txt`: 1–2 presents/s at ~2,000 draws/s with no compiles; GPU thread 74% in `DrawIndirect`, `Rasterizer::BindResources` 46% (`PrepareTextures` 17%, `BindTextures` 11%), `Pipeline::BindResources` 13% (`kk_UpdateDescriptorSets` 13%). The table-cache step made cost O(populated table entries) per draw; gameplay has far more entries than the title (~160). Needed: O(1) per draw.
- Resolved-image cache per (table generation, expected type): rebuild only on table change or texture-cache invalidation.
- Table array in its own persistent descriptor set, updated only when the table/resolution changes, bound without rewriting (needs SPIR-V set/binding decoration, pipeline layout and bind path to agree; enable partially-bound flag properly).

## B. First-time pipeline-compile stalls (plan from a read-only design pass; code references verified there)
Sample `logs/sample-gfx8-play.txt`: ~87% of the GPU thread in `PipelineCache::GetGraphicsPipeline → createGraphicsPipeline → kk_compile_shaders` (`mtl_new_library` ~41%, `mtl_new_render_pipeline` ~21%).
1. Instrument first (`SHADPS4_DBG_PIPE=1`): per-pipeline create time split (constructor vs `createGraphicsPipelineUnique`), `CompileModule` time, pipelines/s, hits/misses, queue depth; xxh3 of each SPIR-V module to compare run 1 vs run 2.
2. Standalone Metal micro-benchmark: N threads compiling unique MSL via `MTL4Compiler` → does it scale? decides worker count.
3. Async graphics pipeline creation: keep `RefreshGraphicsKey`/`GetProgram`/translation/`BuildDescSetLayout`/`GetVertexInputs`/aux SPIR-V on the GPU thread (Phase A, ~2% of time), move only `createGraphicsPipelineUnique` to a worker pool (Phase B) with a self-contained heap-allocated create-data struct; `Draw`/`DrawIndirect` already return cleanly on a null pipeline before touching state, so a not-ready pipeline = skipped draw (optional per-frame wait budget for depth-only / RectList / QuadList). Register on-disk data only on success; failed creates no longer abort. New files `vk_pipeline_compiler.{h,cpp}`.
4. Persistence: create `VkPipelineCache` BEFORE `WarmUp()` (today WarmUp gets a null handle) and persist it (skips NIR/MSL generation, not Metal); make `WarmUp` only enqueue jobs (startup no longer blocks) and re-enable `pipeline_cache_enabled`; measure whether Metal's own cache (`$(getconf DARWIN_USER_CACHE_DIR)com.shadps4-emu.shadps4/com.apple.metal/`) hits on run 2. Prime suspect for misses: SPIR-V that depends on runtime data not in the specialization key (table extent via `checked_index`).
5. Compute pipelines: same pool, always wait (dispatches cannot be skipped); low priority.
6. Optional: KosmicKrisp compiles VS and FS libraries serially per pipeline (`kk_compile_graphics_pipeline`), could be concurrent; Metal 4 archives uncertain.
KosmicKrisp facts: one shared `MTL4Compiler` per device, no driver-side lock in the compile path, compiles per pipeline (not per module), `kk_deserialize_shader` re-runs Metal.
