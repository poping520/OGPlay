# Microsoft.Web.WebView2

Windows x64 构建直接使用此目录。原始 NuGet 包的下载地址、版本、包 SHA-256 和入库文件的
大小及 SHA-256 见 [manifest.json](manifest.json)。运行时使用系统 Evergreen Runtime。

升级时核对上游许可和包哈希，再从 NuGet 包按下表提取原始文件并更新清单。
保留原始字节，包括头文件的 CRLF 换行。CMake 配置时离线校验各文件。

| NuGet 包内路径 | 仓库内相对路径 |
| --- | --- |
| `build/native/include/WebView2.h` | `include/WebView2.h` |
| `build/native/include/WebView2EnvironmentOptions.h` | `include/WebView2EnvironmentOptions.h` |
| `build/native/x64/WebView2LoaderStatic.lib` | `lib/x64/WebView2LoaderStatic.lib` |
| `LICENSE.txt`、`NOTICE.txt` | 原路径 |
