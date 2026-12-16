# ESP32-S31-Korvo-1 / Jarvis 固件工程

这是基于 [Muse Gadget SDK](https://github.com/facebookincubator/muse-gadget-sdk) 的 Korvo / Jarvis 固件开发仓库。沿用现有 Git 历史，不重新初始化 `.git`，不把 Obsidian Vault 或外层工程目录一起入库。上游介绍与授权条款保留在 [README.md](README.md) 和 [LICENSE](LICENSE)。

当前整理只调整入库边界、本地配置加载与说明；Korvo 驱动、UI、语音、唤醒和网关等已有开发改动仍需审阅、测试和提交。这里不是已发布固件的质量认证。

## 1. 仓库边界与入口

Git 根目录是本说明所在的 `firmware/`。从该目录运行 Git 命令，从 `esp32/` 运行固件构建命令。

```text
firmware/
├── .git/                         # 现有 SDK 历史
├── README.md / JARVIS.md / LICENSE
├── esp32/
│   ├── main/                     # app_main、网络、OTA、待机页及屏幕推送
│   ├── components/muse/          # UI、语音和 Jarvis 网关客户端
│   ├── devices/                  # 可入库的公共板级配置及空值模板
│   ├── tools/muse/               # 构建、串口识别及调试工具
│   ├── tests/                    # 主机侧测试
│   ├── sdkconfig.defaults
│   └── partitions_muse.csv
└── linux/                        # 保留上游 Linux SDK，不是 Korvo 构建入口
```

关键文件：

| 文件 | 用途 |
|---|---|
| [`esp32/main/main.c`](esp32/main/main.c) | `app_main()` 入口 |
| [`esp32/main/app.c`](esp32/main/app.c) | 设备生命周期和主逻辑 |
| [`esp32/components/muse/boards/board_korvo_1.c`](esp32/components/muse/boards/board_korvo_1.c) | Korvo 显示、触摸、音频和按键驱动 |
| [`esp32/components/muse/muse_chat_jarvis.c`](esp32/components/muse/muse_chat_jarvis.c) | 本地 Jarvis 网关交互 |
| [`esp32/devices/sdkconfig.muse-korvo-1`](esp32/devices/sdkconfig.muse-korvo-1) | `esp32s31` 公共板配置 |
| [`esp32/tools/muse/board.sh`](esp32/tools/muse/board.sh) | `korvo` 构建 / 烧录入口 |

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

正常构建产物位于 `esp32/build-muse-korvo-1/`；bench 构建位于 `build-muse-korvo-1-bench/`。构建脚本会清理共享的 `managed_components/` 和 `dependencies.lock`，不要并行构建不同板型；运行依赖它们的主机测试前要确保依赖已准备。

烧录前识别实际连接的开发板、检查镜像与分区大小；按 `esp32/AGENTS.md` 及对应板说明操作。整理仓库不包含烧录或清空 NVS，不能把已有 `.bin` 文件当作本次编译成功的证据。

Jarvis 语音、待机信息、屏幕推送和 OTA 依赖**另行部署的本地网关**，不是克隆本仓库就自动可用。当前客户端读取设备主机设置，部分模块保留开发期的局域网 fallback 地址；换网络时要核对主机设置和对应客户端地址，不能默认旧地址通用。

## 4. 提交前检查

以下命令从 `firmware/` 运行：

```sh
git status --short
git diff --stat
git diff --check

# 应显示被忽略的凭据与产物
git check-ignore -v esp32/sdkconfig.token \
  esp32/devices/sdkconfig.muse-korvo-1.local esp32/build-muse-korvo-1/

# 查看可入库候选；这里不应出现真实令牌、本地覆盖、备份或构建目录
git ls-files --cached --others --exclude-standard

# 先检查候选，再暂存源码、公共配置、测试和说明
# 确认工作区都属于本次开发后，也可用 git add -A；不要用 git add -f 加入凭据。
git add README.md JARVIS.md .gitignore esp32/
git diff --cached --stat
git diff --cached --check
# 私下检查暂存差异，确认没有凭据后才提交
git diff --cached
git commit -m "feat: add Korvo Jarvis firmware and local config templates"
```

当前整理没有运行 `git add` 或 `git commit`，原有开发修改仍在工作区。不要将令牌、Wi-Fi 密码、私钥或完整固件包混入提交。

## 5. 后续推送到自己的远程仓库

现有 `origin` 指向 Muse SDK 上游；整理阶段保持它不变。推荐先在自己的账号下创建**空远程仓库**（不预建 README / LICENSE / `.gitignore`），再增加单独的 `publish` 远程，避免误推上游：

```sh
# 从 firmware/ 运行；先核对现有远程，在本机查看即可
git remote -v

# 将下面的占位值换成你自己的 SSH 或 HTTPS URL；不要把 PAT 写入 URL
git remote add publish <YOUR_REMOTE_URL>

# 在完成审阅、测试和 commit 后推送当前 main 分支
git push -u publish main
```

若已有 `publish`，先确认其地址，不要盲目覆盖。若远程不是空仓库，应先获取并检查其历史，再决定合并方式，不要直接强推。此流程保留上游历史，会把 `main` 的可达历史一起推送；本机的 token、Wi-Fi 覆盖和构建产物不会随未跟踪文件一起推送。

远程 URL、认证与实际提交 / 推送在用户确认后再执行。本次没有更改远程、分支或暂存区。
