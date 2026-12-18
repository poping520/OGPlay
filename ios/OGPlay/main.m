// OGPlay iOS 外壳入口。
//
// 原生代码一律在 src/ 由 CMake 构建；本工程只保留此入口。IOS-PORT P0 接入后改为
// 调用 src/frontend/ios 导出的 OGPlayIosMain(argc, argv)（内部经 SDL_RunApp 进入 UIKit）。
// 在此之前只启动一个空的 UIApplication，用于验证签名、安装与 entitlements。

#import <UIKit/UIKit.h>

int main(int argc, char *argv[]) {
    return UIApplicationMain(argc, argv, nil, nil);
}
