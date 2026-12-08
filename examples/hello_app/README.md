# hello_app — 一个 glasses 应用插件的例子

最小可运行的第三方应用插件：轻触时在眼镜上显示一张卡片并说话。证明整条链——
SDK 头文件 → 插件 `.so` → 宿主加载器 → 应用运行——是通的。

## 构建

先构建 wanyi 的模拟器和 UI 库（`glasses_ui` 共享库）：

```sh
cmake -S ../.. -B ../../build -j
cmake --build ../../build -j
```

再构建这个插件。两种指向 SDK 的方式：

**方式一（推荐，第三方用的）：安装后用 `find_package`**

```sh
cmake --install ../../build --prefix /opt/wanyi-sdk   # 安装 SDK（头文件 + libglasses_ui + CMake package）
cmake -S . -B build -DCMAKE_PREFIX_PATH=/opt/wanyi-sdk
cmake --build build -j        # 产出 build/libhello_app.so
```

**方式二（本仓库内，免安装）：指向 wanyi 的构建目录**

```sh
cmake -S . -B build -DWANYI_SDK_ROOT=../../build-core
cmake --build build -j
```

默认走方式二（`WANYI_SDK_ROOT` 指向 `../../build-core`），所以不用先安装也能构建。
如果 `find_package(glasses_sdk)` 找到了已安装的包，会优先用它。

## 运行

```sh
../../build/wanyi_glasses_sim --session ../../sim/sessions/hud_apps.tar \
    --plugin build/libhello_app.so --view --open
```

在查看器里轻触（或场景脚本里的 `tap`）：卡片出现，扬声器说"你好，应用插件已加载"。
（方式二构建的插件需要 `LD_LIBRARY_PATH` 指向 `libglasses_ui.so` 所在的构建目录；
方式一安装的包自带 rpath，通常不用。）

## 它做了什么

- `main.cpp` 实现一个 `SocApp`（轻触时画卡片、说话），用 `WANYI_APP` 宏导出
  `wanyi_app_descriptor()`——宿主加载器找的唯一定符号。
- `CMakeLists.txt` 优先 `find_package(glasses_sdk)`（已安装时），否则用源码树的
  头文件 + 构建目录的 `libglasses_ui.so`（免安装）。
- 头文件全部来自 `include/glasses/app.hpp`（应用 API + UI 库 + 插件入口），
  无依赖（见 `docs/ui-boundaries.md`）。

## 相关

- 插件加载器：`sim/glasses/plugin_loader.{hpp,cpp}`
- 回归测试：`tests/glasses_sim_tests.cpp::test_plugin_loader`（插件 `tests/test_plugin.cpp`）
- 文档：`docs/glasses-sim.md` §4b「第三方应用插件（SDK）」
- SDK 安装：`AGENT_INSTALL_SDK`（默认开），`cmake --install` 产出
  `include/`（staged 头文件）+ `lib/libglasses_ui.so` + `lib/cmake/glasses_sdk/`