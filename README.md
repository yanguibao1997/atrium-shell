# atrium-shell

macOS 风格的玻璃质感 Dock，运行于 Linux / X11。使用 X11 + EGL/OpenGL 绘制带模糊背板的程序坞，包含图标悬停波动、窗口预览等效果，部分渲染代码移植自 Atrium Desktop。

## 构建

依赖：CMake ≥ 3.16、C++20 编译器，以及 pkg-config 管理的 x11、xcomposite、xrender、xrandr、xext、egl、opengl、libpng、freetype2、fontconfig。

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
./build/atrium-shell
```

构建产物包含主程序 `atrium-shell` 与后台截屏辅助进程 `atrium-shell-capture`（通过共享内存发布桌面背板帧）。
