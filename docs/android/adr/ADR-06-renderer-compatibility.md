# ADR-06: Rhift Android Vulkan 1.3 Renderer Compatibility and Surface Ownership

- **Status**: Accepted
- **Date**: 2027-01-01
- **Requirements**: `A6-01..A6-07`, `B12`, `B13`, `B15`, `B18`
- **Owners**: `@a6-rhift`, `@qa-reviewer`

## Context

Desktop Rhift targets Win32/D3D12, XCB/Wayland Vulkan, and deterministic headless rendering. Android requires Vulkan via `VK_KHR_android_surface` (`ANativeWindow`), has wide GPU driver fragmentation across API 28+ devices, applies hardware rotation via `VkSurfaceTransformFlagBitsKHR` pre-transforms, and enforces strict `SurfaceHolder.Callback.surfaceDestroyed` contracts where touching a destroyed `ANativeWindow` causes fatal `SIGSEGV` or GPU hang.

## Decision

1. **Zero Desktop Window Dependencies on Android (`A6-02`)**:
   - `NativeWindow::android { native_window: usize, generation: u64 }` (C ABI `window_kind = 5`, `handle0 = native_window`, `handle1 = generation`) is compiled behind `@target::os("android")`.
   - Android Vulkan bindings enable `VK_KHR_surface`, `VK_KHR_android_surface`, and `VK_KHR_swapchain` with zero Win32, D3D12, XCB, or Wayland links.
2. **Non-Short-Circuiting Vulkan 1.3 Capability Evaluation (`A6-01`)**:
   - `VulkanCapabilityReport` inspects loader and physical device Vulkan 1.3 versions, dynamic rendering, `synchronization2`, timeline semaphores, shader draw parameters, surface extensions, queue presentation support on the real surface, formats, pre-transforms, composite alpha, image counts, memory heaps, present modes, and software/emulated GPU flags.
   - Evaluation **never short-circuits**: `missing_features()` reports **every** missing mandatory capability so incompatible devices fail cleanly with a typed diagnostic before touching unsupported renderer paths.
3. **Strict Lifetime Separation & Generation-Tagged `ANativeWindow` Ownership (`A6-02`, `A6-04`)**:
   - App session, Vulkan device, `ANativeWindow` reference (`ANativeWindow_acquire`/`release`), `VkSurfaceKHR`, and `VkSwapchainKHR` have independent, explicit lifetimes.
   - Every `ANativeWindow_acquire` is matched with `ANativeWindow_release` on every path, including surface-creation failure before `VkSurfaceKHR` exists.
   - `SurfaceHost` (`packages/rhift/src/android/lifecycle.agni`) tags each surface with a monotonically increasing `generation: u64`; stale-generation resize/change events are ignored, and `0x0` extents suspend submission cleanly.
4. **Error Recovery, Frame Pacing & Memory Discipline (`A6-05`, `A6-06`)**:
   - `VK_ERROR_OUT_OF_DATE_KHR`, `VK_SUBOPTIMAL_KHR`, `VK_ERROR_SURFACE_LOST_KHR`, and `VK_ERROR_DEVICE_LOST` execute bounded recovery or a single clean stop with actionable diagnostics (verified via fault-injection hooks).
   - `ChoreographerPacer` enforces single-clock pacing: at most one pending frame callback per surface, zero submissions when clean/idle/invisible/paused (`B15`), and max 2 frames in flight (device-capped).
   - `MemoryBudgetTracker` accounts for render targets, pipeline caches (UUID/driver-keyed with corruption recovery), staging buffers, UI vertices, images, and font atlases with soft limits and LRU eviction on `onTrimMemory`.

## Consequences

- Desktop Vulkan, D3D12, and deterministic headless controls remain untouched and green (`A6-07`).
- Hardware capability limitations (e.g., emulators or older GPUs lacking Vulkan 1.3 mandatory features) are surfaced transparently rather than crashing at runtime.
