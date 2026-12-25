# 在 Altare 上运行

Altare 的 Docker Apps 一个应用只运行一个容器，所以用一体化镜像 `all-in-one`：MCP、网页后台、`nlk` 和 Tailscale 都在里面。它不需要 root、特权或固定用户，只读系统也能运行。自己的服务器请用 [compose 方式](server.md)，隔离更好。

其他只支持单容器的平台（Pterodactyl 面板等）也可以照此设置。

## 开始前

- Altare 的服务条款禁止运行**公共代理或 VPN**。这里的 Tailscale 只连你自己的设备，但部署前请向 Altare 客服确认允许，以免被停用。
- 容器里保存着手机配对密钥和登录密码，能进入你 Altare 团队的人都看得到。

## 1. 准备镜像

GitHub Actions 的「Docker image」工作流会在代码更新后自动测试、构建并发布 `ghcr.io/你的用户名/netherlink:latest`（用户名小写，只有 x86-64 版）。自己的 fork 要先在 Actions 页面启用工作流。

镜像里没有任何密码。第一次发布后到 GitHub 的 Packages 页面确认它是 Public，否则 Altare 拉取不到：打开该包 → Package settings → Change visibility。

也可以自己构建。在仓库目录里先运行 `git submodule update --init --recursive` 和 `docker login ghcr.io`，然后：

```bash
docker build -f docker/Dockerfile --target all-in-one --platform linux/amd64 -t ghcr.io/你的用户名/netherlink:latest .
```

```bash
docker push ghcr.io/你的用户名/netherlink:latest
```

## 2. 创建应用

在 Altare 新建 Docker App：

| 设置 | 值 |
|---|---|
| 镜像 | `ghcr.io/你的用户名/netherlink:latest` |
| 启动命令 | 留空，使用镜像自带的 |
| 内存 | 1 GB 以上 |
| 端口 | 用默认的主端口，程序自动读取 `SERVER_PORT` |

环境变量：

| 名称 | 值 |
|---|---|
| `TS_AUTHKEY` | Tailscale 的 auth key，见下 |
| `CONSOLE_USER` | 后台用户名，不填为 `admin` |
| `CONSOLE_PASSWORD` | 后台密码，至少 12 位 |
| `MCP_ALLOW` | 可以不填，默认 `read,control,sync`；不想让 Agent 推送 Mod 就写 `read,control` |
| `DATA_DIR` | 持久磁盘的挂载目录；自动识别 `/home/container` 和 `/data`，其他位置才需要填 |

也可以用 `MCP_TOKEN` 指定至少 32 位的令牌，不填则随机生成。写在环境变量里的值每次启动都会覆盖 `nlkctl` 的修改。

auth key 在 [Tailscale 的 Keys 页面](https://login.tailscale.com/admin/settings/keys)生成。磁盘能持久保存时用一次性的即可，登录成功后可以从环境变量里删掉；否则每次重新部署都要登录，需要勾选 Reusable。

## 3. 查看连接信息

启动后，在应用的控制台里输入：

```
nlkctl show
```

[server.md](server.md) 里的 `nlkctl` 命令都能这样用，只有 `--ask` 除外。修改密码的结果会显示在控制台日志里。

## 4. 使用

- **后台**：在登录了同一个 Tailscale 账号的设备上打开 `nlkctl show` 里的 Console 地址。
- **手机**：在 NetherLink App 里手动填写 Phone 地址和后台给出的配对码。
- **Claude**：填写 MCP 地址，用后台的用户名和密码登录（OAuth），或填写请求头，见 [连接 Claude](server.md#连接-claude)。需要在 Tailscale 里允许 HTTPS 和 Funnel。

### 用 Altare 的域名代替 Funnel

在应用的 Network → Domains 里给主端口添加一个 **HTTPS** 类型的域名，再设置环境变量 `PUBLIC_URL=https://你的域名` 并重启。Claude 里就填 `https://你的域名/mcp`。

不要用 `http://IP:端口` 连接 MCP，令牌会以明文传输。主端口上只有 MCP；后台和手机连接不会从 Altare 的公网端口暴露。

## 限制

- 推送的 Mod 直接流进手机，不占磁盘。单个文件不超过 48 MB，适应常见的 100 MB 临时目录；临时目录更大时可以调高 `MAX_FILE_MB`，临时目录至少要有它的两倍。
- 平台如果限制 UDP，Tailscale 会改走中继，截图和同步会变慢。
