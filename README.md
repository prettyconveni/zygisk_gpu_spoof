# zygisk_gpu_spoof

Zygisk 驱动层 GPU 伪装库（OpenGL `GL_RENDERER` / Vulkan `deviceName`），供 `sys_display_opt` 模块的 `zygisk/arm64-v8a.so` 使用。

- 源码：`jni/main.cpp`（v2，含 GOT 改写 + dlopen 拦截）
- 编译：GitHub Actions → Actions → Build Zygisk GPU Spoof → Run workflow，产物 `zygisk-arm64-v8a`
