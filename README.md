# ShotOcr

Windows 10（1703+）/ 11 x64 原生托盘工具。C++17 + Win32，无第三方运行库，单个 EXE。

## 使用

运行 `build\ShotOcr.exe`，在目标输入框放好光标：

- **Ctrl+Shift+S**：冻结桌面，拖动框选，松开即识别。Esc / 右键取消。
- **Ctrl+Shift+H**：开始录音，**空格**结束并识别。Esc / 右键取消，60 秒自动提交。
- 左键单击托盘图标默认启动截图识别。可在托盘右键菜单中将左键动作切换为语音识别，重启后保留选择。

识别成功自动复制，有输入目标且焦点仍在原处时粘贴一次，不发送回车。没有输入目标或已切换窗口时仅复制。截图框选结束立即恢复原焦点；录音条和识别提示不抢焦点。等待 Ctrl / Shift / Alt / Win 松开后才粘贴，不释放用户按着的键。剪贴板写入失败时不粘贴。

录音、框选、网络识别和等待粘贴期间均可取消。取消后迟到的结果被丢弃。截图和录音仅在内存中处理，提交至所选渠道进行识别，不生成本地媒体文件。有道 OCR 按返回的行顺序保留换行。

## 场景配置

托盘右键第一项「配置文件」可切换场景。「设置」中可新建、复制、重命名、删除和编辑场景，点击保存生效。每份配置独立选择 OCR 和语音渠道，默认均为有道。托盘左键动作和有道语音语言也随场景切换。

- 有道：在设置中粘贴登录后有道网页识别请求的完整 Cookie 值（省略 `Cookie:`）。使用有道时，程序空闲两小时后保活，遇到 401 时刷新并重试一次。
- 讯飞：仅用于语音。在设置中填写全局共享的 APPID、API Key 和 API Secret。录音结束后按帧发送 PCM 至[语音听写大模型（中英）V2.0](https://www.xfyun.cn/doc/spark/spark_zh_iat_new.html)，支持中英混合听写。
- DeepSeek：在设置中填写全局共享的 DeepSeek API Key。[OCR](https://api-docs.deepseek.com/zh-cn/guides/ocr/) 上传框选 PNG，移除定位标记和坐标。[语音识别](https://api-docs.deepseek.com/zh-cn/guides/asr/) 仅上传 WAV，自动识别语言。
- 阿里百炼：填写北京地域 WorkspaceId、API Key 和 Model ID（默认 `qwen3.8-omni-flash`）。OCR 与语音共用连接参数。「OCR思考」和「语音思考」独立设置，可选 `none`（默认关闭）、`low`、`medium`、`xhigh`。使用 JSON 模式，分别读取 `text` 和 `transcript`。
- 百炼新建场景预填系统提示词。清空后仅保留程序固定的 JSON 格式要求。灰色文字仅作示例。语音用户提示词 1 可填写业务场景、可能涉及词汇，提示词 2 可补充处理要求。
- **百炼语音默认随录音上传鼠标所在显示器的截图**，在录音提示出现前截取。可选不上传、最长边 720 / 1080 / 1440（默认）/ 1920 px 或原图尺寸。截图等比缩小，JPEG 质量 85。百炼 OCR 使用框选原图。图片超过 1,310,720 像素时自动开启高清模式。

场景 JSON 和当前选择保存在 `%LOCALAPPDATA%\ShotOcr\Profiles`。Cookie 和 API Key 全局共享，使用 Windows DPAPI 加密后存入 `HKCU\Software\ShotOcr`，留空保存可清除。

## 编译

安装标准 **Visual Studio 2022 Build Tools → 使用 C++ 的桌面开发**（MSVC x64、Windows SDK），然后运行：

```bat
build.cmd
```

脚本通过 `vswhere` 定位安装并调用 `vcvars64.bat`，只影响当前构建进程的环境。输出为 `build\ShotOcr.exe`，使用静态 C++ 运行库，可直接复制运行。

## 实现

- `src/main.cpp`：托盘、全局快捷键、GDI 截图蒙层、WinMM 录音、焦点与剪贴板、单个网络工作线程。
- `src/service.cpp`：WIC PNG/JPEG 编码、Base64、PCM WAV 封装、WinHTTP 和 JSON 响应解析。
- `src/settings.cpp`：设置窗口、配置文件和凭据管理。
- 有道截图：PNG → Base64 → `POST https://ai.youdao.com/new/api/demo/ocrapi1`，携带登录 Cookie、同源 Origin 和 OCR 产品页 Referer，表单 `imgBase=data:image/png;base64,...&lang=&company=`，取 `lines[].words`。
- 有道语音：16kHz / 单声道 / 16 位 PCM WAV，录完后 `POST https://ai.youdao.com/new/api/demo/asr?lang=zh-CHS`（英文 `en`），multipart 文件字段 `audioData`，取 `result`。

接口字段参照有道官网的[文字识别演示](https://ai.youdao.com/new/product-ocr-print.s)和[短语音演示](https://ai.youdao.com/new/product-asr.s)。快捷键占用、设备或接口错误通过提示条显示。普通权限进程无法向管理员权限窗口注入粘贴，此时仍可手动粘贴剪贴板文字。
