# EndfieldQuickLaunch

直接启动《明日方舟：终末地》(Arknights: Endfield)，跳过官方启动器界面。

## 项目作用

- 复用本机已安装的正版官方启动器 `Games.exe`，不伪造、不修改、不复制它。
- 默认不写任何文件；仅在 `--debug` / `--config` 时于 exe 同目录生成日志或配置。
- 仅支持 Windows 10/11 x64；需要保留正版官方启动器，程序以管理员权限运行（清单已声明 `requireAdministrator`）。

## 使用方法

### 构建

需要 MinGW-w64（`g++`、`windres`）：

```cmd
build.bat
```

生成 `EndfieldQuickLaunch.exe`。运行测试：

```cmd
cd test
run.bat
```

### 运行

```cmd
:: 自动查找游戏和官方启动器
EndfieldQuickLaunch.exe

:: 指定路径
EndfieldQuickLaunch.exe --game "D:\Games\Endfield\Endfield.exe" --parent "C:\Program Files\Hypergryph Launcher\1.6.0\Games.exe"

:: 先诊断 / 预演
EndfieldQuickLaunch.exe --diagnose
EndfieldQuickLaunch.exe --dry-run

:: `--` 之后的参数传给游戏
EndfieldQuickLaunch.exe -- -force-d3d11
```

| 参数 | 说明 |
|---|---|
| `--game <路径>` | `Endfield.exe` 路径 |
| `--parent <路径>` | 官方启动器 `Games.exe` 路径（也接受 `Launcher.exe` 或安装目录） |
| `--inject <dll>` | 启动后注入指定 DLL |
| `--inject-timeout <毫秒>` | 等待 `GameAssembly.dll` 的上限，默认 90000，`0` 为立即注入 |
| `--config` | 在 exe 同目录读写 `config.ini`，缓存游戏/启动器路径 |
| `--debug` | 把输出写到 exe 同目录的 `last-run.log` |
| `--no-wait` | 启动后立即返回，由看护进程在游戏退出后清理父进程 |
| `--force` | 忽略签名或签名者校验失败继续 |
| `--no-parent` | 不伪造父进程直接启动（仅适用于不校验的版本） |
| `--steam` | 设置 Steam 环境变量（AppID 4732690） |
| `--diagnose` / `--dry-run` | 只诊断 / 只打印将要执行的命令，不启动 |
| `-h`, `--help` | 显示帮助 |

`--game`、`--parent` 省略时自动查找；`--config` 是每次运行都要带的开关，程序不会在别处记忆配置。

## 原理简述

1. 找到本机正版官方启动器 `Games.exe`，验证其 Authenticode 签名及签名者。
2. 以 `CREATE_SUSPENDED | CREATE_NO_WINDOW` 启动它并保持挂起，主线程永不恢复，因此不显示界面、不执行启动器逻辑。
3. 通过 `PROC_THREAD_ATTRIBUTE_PARENT_PROCESS` 让 `Endfield.exe` 的直接父进程指向这个挂起的官方进程；游戏侧对父进程映像名、签名、签名者的校验因此通过。
4. 恢复游戏运行；游戏退出后由本程序或看护进程清理隐藏父进程。

## License

MIT
