# ESP32-S31-Korvo-1 / Jarvis 固件工程

这是基于 [Muse Gadget SDK](https://github.com/facebookincubator/muse-gadget-sdk) 的 Korvo / Jarvis 固件开发仓库。沿用现有 Git 历史，不重新初始化 `.git`，不把 Obsidian Vault 或外层工程目录一起入库。上游介绍与授权条款保留在 [README.md](README.md) 和 [LICENSE](LICENSE)。

当前仓库已包含 Korvo-1 驱动、简体中文 UI、WakeNet9 本地唤醒词、TF 卡长录音豆、Token 独立页、双小团子头像切换、统一 `muse_gateway` 客户端与本地 LAN OTA 校验修复（详见提交历史）。这里仍不是量产级安全认证，涉及公网部署前请按需替换签名私钥与传输层配置。

## 1. 仓库边界与入口

Git 根目录是本说明所在的 `firmware/`。`origin` 保留指向 Meta 上游 `facebookincubator/muse-gadget-sdk`，个人发布远程为 `publish`（`https://github.com/peyoba/jarvis-firmware.git`）。从 `firmware/` 运行 Git 命令，从 `esp32/` 运行固件构建命令。

```text
firmware/
├── .git/                         # 保留上游 SDK 历史 + Korvo/Jarvis 提交
├── README.md / JARVIS.md / LICENSE
├── esp32/
│   ├── main/                     # app_main、网络、OTA 轮询、待机页及屏幕推送
│   ├── components/muse/          # UI、中文与字库、语音/唤醒、录音豆、Token 页、统一网关客户端
│   ├── devices/                  # 可入库的公共板级配置及空值模板
│   ├── tools/muse/               # 构建、串口识别、头像打包及看板预览工具
│   ├── tests/                    # 主机侧单元测试（含 197 项用例）
│   ├── sdkconfig.defaults
│   └── partitions_muse.csv       # 4M+4M OTA + 4M WakeNet model 分区
└── linux/                        # 保留上游 Linux SDK，不是 Korvo 构建入口
```

关键文件：

| 文件 | 用途 |
|---|---|
| [`esp32/main/main.c`](esp32/main/main.c) | `app_main()` 入口 |
| [`esp32/main/app.c`](esp32/main/app.c) | 设备生命周期、本地网关 OTA 校验与主逻辑 |
| [`esp32/components/muse/boards/board_korvo_1.c`](esp32/components/muse/boards/board_korvo_1.c) | Korvo-1 显示、GT1151 触摸、ES8389 音频和按键驱动 |
| [`esp32/components/muse/muse_gateway.c`](esp32/components/muse/muse_gateway.c) | 统一网关 URL 解析、`X-Jarvis-Token` 鉴权、有界 HTTP GET 与 UTF-8 裁剪 |
| [`esp32/components/muse/muse_chat_jarvis.c`](esp32/components/muse/muse_chat_jarvis.c) | 本地 Jarvis 网关语音对话与模式同步客户端 |
| [`esp32/components/muse/muse_wake.c`](esp32/components/muse/muse_wake.c) | WakeNet9「Jarvis」本地唤醒词 |
| [`esp32/components/muse/muse_recorder.c`](esp32/components/muse/muse_recorder.c) | TF 卡长录音豆落盘、崩溃恢复与网关同步（配套 `_store.c` / `_ui.c`） |
| [`esp32/components/muse/muse_token.c`](esp32/components/muse/muse_token.c) | 全屏今日 Token 用量独立页 |
| [`esp32/components/muse/muse_locale.h`](esp32/components/muse/muse_locale.h) | Korvo 简体中文开关与 CJK 字库绑定 |
| [`esp32/devices/sdkconfig.muse-korvo-1`](esp32/devices/sdkconfig.muse-korvo-1) | `esp32s31` 公共板配置（关闭 PSRAM XIP、默认关闭开机 BLE、开启 WakeNet9） |
| [`esp32/tools/muse/board.sh`](esp32/tools/muse/board.sh) | `korvo` 构建 / 烧录入口 |
| [`esp32/tools/muse/prepare_owner_avatar.py`](esp32/tools/muse/prepare_owner_avatar.py) / [`prepare_dango_girl.py`](esp32/tools/muse/prepare_dango_girl.py) | 本地双小团子 RGB565 位图头像打包脚本（资源留在 gitignored `components/muse/avatar/`） |

外层 `muse-gadget-sdk` 若为指向本目录的符号链接，只是同一仓库的另一个入口，不要再初始化一份仓库。

## 2. 本地配置与敏感文件

公共板配置中的 Wi-Fi SSID、密码保持空值。新机器首次配置时执行以下命令；`cp -n` 不覆盖已经存在的本地文件：

```sh
cd esp32
cp -n devices/sdkconfig.muse-korvo-1.local.example devices/sdkconfig.muse-korvo-1.local
cp -n sdkconfig.token.example sdkconfig.token
```

然后在本机编辑这两个文件填入 Wi-Fi 参数和 Muse SDK token；不要粘贴到 Git 提交、日志或聊天中。当前机器原有的完整板配置已保存在 `.local` 文件中，原令牌文件也保留，**不要用模板覆盖它们**。

`tools/muse/board.sh` 按以下顺序加载配置（靠后的配置覆盖前面的默认值）：

1. `sdkconfig.defaults`
2. `devices/sdkconfig.muse`
3. `devices/sdkconfig.muse-<profile>`
4. `devices/sdkconfig.muse-<profile>.local`，若存在
5. `sdkconfig.token`，若存在
6. `devices/sdkconfig.muse-bench`，仅 `MUSE_BENCH=1`

**已有构建目录中的生成 `sdkconfig` 优先于上述默认值。** 修改覆盖文件后，先私下备份该构建的 `sdkconfig`，再用 `menuconfig` 更新，或移除生成配置后重建；不要贸然删除现有开发配置或整个构建目录。

这些本地文件 / 产物不入库：

- `esp32/sdkconfig.token`、`devices/sdkconfig.*.local` 及其 `.old` 备份。
- `build/`、`build-*/`、生成的 `sdkconfig`、`managed_components/`、`dependencies.lock`。
- 分区备份 `esp32/backup/`、根目录 `backups/`、日志、缓存和本机 IDE 配置。
- 生产签名私钥 `release_signing_key.pem`、`factory_test_signing_key.pem`。

`.example` 文件只提交空值。原始分区备份、NVS 和编译后的固件可能含连接参数或令牌，即使源码已脱敏，也不要直接作为公开仓库附件上传。

仓库里的 `esp32/dev_signing_key.pem` 是**上游公开的开发测试密钥**，不是生产秘密；保留它以兼容现有开发构建，禁止用于生产签名。测试里的示例 SDK token 是上游 fixture。第三方文件及 Jollybot avatar 的特殊授权以根 README 为准，不能一概重新授权。

`.gitignore` 不会清除已提交的秘密。若以后发现真实凭据进过历史，应先撤销 / 轮换凭据，再在推送前单独评估历史清理，不要只依赖忽略规则。

## 3. 构建和验证

需要 Python 3、主机 C/C++ 编译器及 ESP-IDF 工具链。

**工具链差异：** 上游 [`esp32/AGENTS.md`](esp32/AGENTS.md) 要求 ESP-IDF v6.0.1；当前 Korvo 移植使用 `esp32s31` 预览目标，构建脚本自动加入 `--preview`。整理时本机既有构建记录对应的 IDF 源码提交为 `055ba9d3f9c6fd9a0efacd4993a2a942972dd65d`，不是 v6.0.1 标签。此处记录的是环境事实，不代表已验证该版本或 v6.0.1 可重新构建 Korvo；在另一台机器上需确认工具链支持此预览目标及依赖。

在本机激活合适的 ESP-IDF 环境，或显式设置 `IDF_EXPORT` 指向其 `export.sh` 后：

```sh
cd esp32
./tools/muse/board.sh build korvo

# 隔离的配置加载回归测试，不需要 IDF 或开发板
python3 -m unittest discover -s tests -p 'test_muse_board_defaults.py' -v

# 全部主机测试；部分测试需要 managed_components 中的 cJSON
python3 -m unittest discover -s tests -p 'test_*.py'
```

正常构建产物位于 `esp32/build-muse-korvo-1/`（含双头像配置时可在独立目录如 `build-muse-korvo-1-dango-switch/` 用 `idf.py -B <dir> build` 增量构建，避免 `board.sh` 清理 `managed_components/`）。运行依赖 `cJSON` 的主机测试（如 `test_muse_token_page.py`）前要确保 `managed_components/` 已准备。

烧录前识别实际连接的开发板、检查镜像与分区大小；仅更新应用固件且保留 NVS 配网/令牌与唤醒词分区时，可在激活 ESP-IDF 后只写 `0x20000` 的 `muse-gadget.bin`。

Jarvis 语音、待机信息、屏幕推送、长录音豆同步与 OTA 依赖**另行部署的本地网关**（配套仓库：`peyoba/jarvis-gateway`），不是克隆本仓库就自动可用。统一网关客户端（`muse_gateway.c`）读取 NVS 中的 `hatch.host` 与 `hatch.token`（支持 `host`、`host:port`、`http(s)://...`），未配置或保留默认占位符时拒绝发起请求。

## 4. 提交与推送规范

日常开发后从 `firmware/` 核对忽略规则、运行全部主机单测（`test_*.py`）与 ESP-IDF 实机编译，再提交并推送至个人远程 `publish`（不要把 PAT 写入 `.git/config`，不要误推上游 `origin`）：

```sh
# 核对工作区与敏感文件忽略状态
git status --short
git check-ignore -v esp32/sdkconfig.token \
  esp32/devices/sdkconfig.muse-korvo-1.local esp32/build-muse-korvo-1/

# 运行全部主机侧测试
cd esp32 && python3 -m unittest discover -s tests -p 'test_*.py'

# 走 gh 凭证助手通过 HTTPS 推送到 publish/main（不写入明文令牌）
cd .. && git -c credential.helper='!gh auth git-credential' push publish main
```
