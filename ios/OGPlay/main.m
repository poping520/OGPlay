// OGPlay iOS 外壳入口。
//
// 原生代码一律在 src/ 由 CMake 构建；本工程只保留此入口，调用
// src/frontend/ios 导出的 OGPlayIosMain(argc, argv)（内部经 SDL_RunApp 进入 UIKit）。

#import <UIKit/UIKit.h>

int OGPlayIosMain(int argc, char** argv);

int main(int argc, char *argv[]) {
    return OGPlayIosMain(argc, argv);
}
