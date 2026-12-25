# 用 Docker 运行 NetherLink：MCP 与网页后台

让 Claude 网页版、手机版等 Agent 通过公网 MCP 调试手机里的游戏，自己在浏览器里用完整的工作台。

```
Claude ──公网 HTTPS（令牌）──> Tailscale Funnel ──> MCP ─┐
浏览器 ──Tailscale 内（用户名和密码）──────────────> 后台 ─┴─> nlk <──Tailscale──（主动连接）手机 App
```

- 所有容器都以 UID 10001 运行：没有 root、没有任何 Linux capability，根文件系统只读。宿主机上只在 `127.0.0.1:8081` 开后台端口，用于首次连接 Tailscale。
- 容器**不保存 Mod 文件**。Agent 自己持有仓库，文件以流的方式穿过容器直接写进手机，每次只有一小批在内存里，传完即删。
- 公网只能访问 MCP 和它的授权页。后台和手机连接只在你的 Tailscale 网络内。

只能运行单个容器的托管平台见 [在 Altare 上运行](altare.md)。

## 部署

需要 Docker Compose，以及一个 Tailscale 账号。在管理后台的 DNS 页打开 MagicDNS 和 HTTPS Certificates，并在 Access controls 里允许 Funnel：

```json
"nodeAttrs": [{ "target": ["autogroup:member"], "attr": ["funnel"] }]
```

拉取子模块并启动（第一次要编译，需要几分钟到十几分钟）：

```bash
git submodule update --init --recursive
```

```bash
cd docker
```

```bash
docker compose up -d --build
```

想自己指定用户名和密码，就在启动前把 `.env.example` 复制成 `.env` 并填写：

```bash
CONSOLE_USER=admin
CONSOLE_PASSWORD='至少 12 位的密码'
```

同样可以用 `MCP_TOKEN`（至少 32 位）和 `MCP_ALLOW` 指定 Agent 的令牌和权限。改完 `.env` 后重新运行 `docker compose up -d` 生效。这里填了的值每次启动都会覆盖 `nlkctl` 的修改；留空的在第一次启动时随机生成，这样查看：

```bash
docker compose exec netherlink nlkctl show
```

然后连接 Tailscale，任选一种：

- **在后台点链接登录**：在这台机器上打开 `http://localhost:8081/` 并登录，点右上角的 ×，再点「连接 Tailscale」和「打开 Tailscale 登录」。在新标签页授权后，后台会自动变成已连接。
- **命令行**：运行 `docker compose exec netherlink nlkctl connect`，用任意浏览器打开它给出的链接。
- **不用浏览器**：把 auth key 填进 `.env` 的 `TS_AUTHKEY` 再启动。

服务器不在身边时，先在自己电脑上转发端口，再打开 `http://localhost:8081/`：

```bash
ssh -L 8081:127.0.0.1:8081 用户名@服务器
```

连上后服务会自动设置公网 MCP 入口和 Tailscale 内的后台入口。如果 HTTPS 或 Funnel 还没允许，后台的同一个窗口会给出允许它的链接，允许后一分钟内自动生效。

## 查看和修改连接信息

命令都在 `docker/` 目录里运行，修改**立即生效**，不用重启。

| 命令 | 作用 |
|---|---|
| `docker compose exec netherlink nlkctl show` | MCP 地址和令牌、后台地址、用户名和密码、手机要填的地址、Tailscale 状态 |
| `docker compose exec netherlink nlkctl mcp token` | 换一个随机 MCP 令牌，旧的立即失效；也可以在后面写自己的令牌 |
| `docker compose exec netherlink nlkctl mcp allow read,control,exec,sync` | 设置 Agent 能用的权限 |
| `docker compose exec netherlink nlkctl mcp clients` | 查看用 OAuth 登录的 Agent；`nlkctl mcp revoke ID` 或 `all` 让它们退出 |
| `docker compose exec netherlink nlkctl console user 名字` | 改后台用户名 |
| `docker compose exec netherlink nlkctl console password` | 换随机密码；加 `--ask` 则手动输入，不会留在命令历史里 |
| `docker compose exec netherlink nlkctl connect` | 连接 Tailscale，给出登录链接；`nlkctl disconnect` 断开 |
| `docker compose exec netherlink nlkctl tailscale status` | 转给 `tailscale` 命令，`ip -4`、`funnel status` 等同样可用 |

改用户名或密码后，已登录的浏览器都会退出。为了能查看，密码和令牌以明文存放在数据卷的 `server.json` 里，只有容器用户能读。能在这台机器上运行 Docker 命令的人都看得到，这样的人本来也能控制整个容器。

## 连接手机

1. 手机安装 Tailscale 并登录同一个账号，再安装 NetherLink App。
2. 打开后台，点「连接设备」，得到 6 位配对码。
3. 在 App 的配对页手动填写 `nlkctl show` 里的 Phone 地址（`100.x.x.x:47100`）和配对码。

自动搜索找不到 Tailscale 里的电脑，第一次必须手填；之后自动重连。

不要把 47100 端口开到公网：这条连接本身没有加密，配对过的一方能在游戏里执行代码。

## 连接 Claude

在 Claude 网页版的连接器设置里添加自定义连接器，地址填 `https://<主机名>.<tailnet>.ts.net/mcp`。认证方式二选一：

- **OAuth 登录**：不用填令牌。点连接后会打开授权页，确认跳转目标是 `claude.ai`，再输入**后台的用户名和密码**。
- **请求头**：名称 `Authorization`，值 `Bearer <令牌>`。

添加后手机版也能使用。命令行里的 Claude Code 用 OAuth 时，添加后运行 `/mcp` 登录：

```bash
claude mcp add --transport http netherlink https://<主机名>.<tailnet>.ts.net/mcp
```

用令牌时在后面加上 `--header "Authorization: Bearer <令牌>"`。

### OAuth 登录

- 授权页在公网地址上，知道地址的人都能打开，所以后台密码要够强。连续输错 5 次后要等待，时间逐次加长，最多 5 分钟；这个限制和后台登录分开计算。通过授权页只能得到 MCP 权限，进不了后台。
- 只有自己刚刚发起连接时才输入密码。别人发来的授权链接不要登录。
- 授权 90 天不用会失效。修改后台用户名或密码会让所有 OAuth 登录失效，更换 MCP 令牌不会。
- `nlkctl mcp clients` 查看已登录的 Agent，`nlkctl mcp revoke ID` 或 `nlkctl mcp revoke all` 让它们退出。
- 需要知道公网地址：连上 Tailscale，或设置 `PUBLIC_URL`。支持动态注册（DCR），不需要填写 Client ID。

### 权限

| 权限 | 内容 | 默认 |
|---|---|---|
| `read` | 状态、日志、截图、控件、存档列表，查询 API 文档 | 开 |
| `control` | 启动、停止、重载、点击和输入 | 开 |
| `exec` | 在游戏里执行任意 Python、运行测试 | 关 |
| `sync` | 把 Mod 推送到手机。推送整个 Mod 会**替换**该存档启用的包 | 开 |
| `worlds` | 新建、删除存档，清空存档数据 | 关 |

令牌和 OAuth 登录都有这里开放的全部权限。怀疑泄露时立即换令牌，并运行 `nlkctl mcp revoke all`。Agent 看不到配对码，配对只能在后台完成。

### 查询 API 文档

镜像里带有 [mcdk-assistant](https://github.com/GitHub-Zero123/mcdk-assistant) 的资料库，Agent 可以直接查，手机不在线也能用：

- `minecraft_docs`：网易 ModSDK 的接口、事件、枚举，网易教程，Bedrock Wiki，JSON 格式，ShaderSDK，QuModLibs，以及原版资源名。
- `minecraft_sapi`：国际版 Script API（`@minecraft/server`）的符号和签名。

没有开放它的 `minecraft_py`（项目分析与代码审查）：它读取本机目录，而容器里没有项目。需要时在自己电脑上单独运行 mcdk-assistant。

资料随镜像固定在一个版本，由 `docker/Dockerfile` 里的 `MCDK_ASSISTANT`（提交号）决定；更新资料就改它再重新构建。

### Agent 怎样推送 Mod

文件直接流式写进手机，只传手机上没有或内容不同的部分，容器里不留副本。

**整个 Mod**：`mod_push_url` 给出一次性地址（10 分钟内有效），Agent 在仓库目录里运行：

```bash
git archive --format=tar.gz HEAD | curl -sST - 地址
```

包含未提交的修改时用 `tar -cz . | curl -sST - 地址`。这一遍只比较、不改动手机，返回预览和一个 `apply` 地址；确认后对 `apply` 地址再运行一次同样的命令，才会写入手机并重载。两遍的内容必须相同。

**少量文件**：`mod_write` 直接改手机上某个包里的文件，不影响存档启用的其他包。`mod_files` 查看手机上现有的包和文件。

- Agent 的运行环境要能访问你的 Funnel 域名；Claude 网页版的代码环境默认可能不允许，需要在设置里放行，否则用 `mod_write`。
- 手机必须在线。中途断线时，手机上可能只更新了一部分文件，重新推送即可，已传完的不会重传。
- 单个文件默认不超过 64 MB（`MAX_FILE_MB`）。

## 网页后台

地址是 `https://<主机名>.<tailnet>.ts.net:8443/`，只有 Tailscale 网络内的设备能打开；在服务器本机也可以用 `http://localhost:8081/`（Safari 不支持这种方式登录）。它就是桌面工作台编译成的 WebAssembly，页面和快捷键相同，区别是：

- 服务器没有 Mod 文件，所以不能在后台选择目录、导入项目文件或点同步，这些由 Agent 完成。
- 右上角的 × 打开「连接与账户」：连接或断开 Tailscale、查看各个地址、退出登录。浏览器不能打开本地文件位置，手机上按横屏缩放显示。
- 连续输错 5 次密码后要等待，时间逐次加长，最多 5 分钟。登录 12 小时后失效。

## 常见问题

- **`nlkctl show` 的地址是 unknown**：还没连接 Tailscale，运行 `nlkctl connect`。
- **Claude 连不上**：运行 `nlkctl tailscale funnel status`，确认 443 显示 `Funnel on`；没有的话看后台「连接与账户」里的提示，并检查上面的 HTTPS 和 `nodeAttrs` 设置。
- **不用 Tailscale**：自己准备反向代理，用 `PUBLIC_URL`、`PUBLIC_ADDR` 说明地址。后台必须走 HTTPS，否则浏览器不保存登录状态。
- **备份**：数据卷 `netherlink_data` 里有配对密钥和凭据，`netherlink_tailscale` 是 Tailscale 身份，都要当作密码保管。
