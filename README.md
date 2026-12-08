# NJUPT_ESP32_Autologin

基于 ESP32-S3 的南京邮电大学（NJUPT）校园网自动登录器。设备连接路由器后持续探测外网，一旦发现被校园门户劫持，就调用 Dr.COM ePortal 接口自动完成认证，断网后按指数退避重试。

An ESP32-S3 based auto-login client for the NJUPT campus network. It connects to your router, probes internet connectivity, and automatically authenticates against the Dr.COM ePortal when the captive portal hijacks traffic.

> 本项目仅用于自动化**自己账号**的登录，请遵守学校网络使用规定。仅供学习交流。
>
> This project only automates login for **your own account**. Follow your university's network policy. For educational use only.

---

## 功能特性 / Features

- 上电自动连接 Wi-Fi，断线自动重连
- 通过 `generate_204` 探测真实外网连通性，避免误判
- 从门户页面自动解析本机校园网 IP（`v46ip`），无需手工填写
- 依次尝试 HTTPS / HTTP / 域名回源三种 ePortal 登录入口
- 登录失败指数退避重试，成功后恢复定时探测
- 所有凭据通过 `menuconfig` 配置，不写入源码
- 附带 PC 端 Selenium 版脚本，可作为兜底或调试工具

---

## 目录结构 / Project layout

```
.
├── CMakeLists.txt            # 顶层工程定义
├── main/
│   ├── CMakeLists.txt
│   ├── Kconfig.projbuild     # 凭据与参数配置项
│   └── main.c                # Wi-Fi 连接、连通性探测、门户登录
├── autologin.py              # PC 端 Selenium 自动登录脚本
├── env.example               # PC 脚本环境变量示例
├── sdkconfig.defaults        # 非敏感默认配置
└── .devcontainer/            # ESP-IDF 容器开发环境
```

---

## 硬件要求 / Hardware

- ESP32-S3 开发板（工程默认目标为 `esp32s3`）
- 一个已连入校园网的路由器（设备通过 Wi-Fi 接入）

---

## 快速开始 / Getting started

### 1. 准备 ESP-IDF 环境

需要 ESP-IDF v5.x 或 v6.x：

```bash
. $IDF_PATH/export.sh
```

也可以直接用仓库内的 Dev Container（`espressif/idf` 镜像）。

### 2. 配置凭据

凭据保存在 `sdkconfig` 中，该文件已被 `.gitignore` 忽略，不会提交到仓库。

```bash
idf.py set-target esp32s3
idf.py menuconfig
```

进入 **AutoLogin Configuration**：

| 配置项 | 说明 |
| --- | --- |
| `Wi-Fi SSID` | 路由器 Wi-Fi 名称 |
| `Wi-Fi password` | 路由器 Wi-Fi 密码（开放网络留空） |
| `Portal account` | 校园网账号（学号） |
| `Portal ISP suffix` | 运营商后缀，如 `@cmcc` / `@telecom` / `@unicom` |
| `Portal password` | 校园网密码 |
| `Internet probe interval (ms)` | 外网探测间隔，默认 15000 ms |

> 未配置 SSID 或账号时，固件会在启动日志中提示并停止。

### 3. 编译、烧录、查看日志

```bash
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor
```

（Windows 下端口形如 `COM10`，可用 `idf.py -p COM10 flash monitor`。）

正常运行时日志大致如下：

```
I (1234) autologin: Connecting to Wi-Fi "..."
I (4567) autologin: Wi-Fi connected, got IP 10.10.x.x
W (8901) autologin: Probe ... returned HTTP 302 (captive portal)
I (8902) autologin: Captive portal reports UserIP 10.10.x.x
I (9100) autologin: Logging in as ********@cmcc (IP 10.10.x.x)
I (9500) autologin: Internet is online after login
```

---

## PC 端脚本（可选）/ PC script (optional)

```bash
pip install selenium
cp env.example .env        # 填入自己的账号密码
set -a; source .env; set +a
python3 autologin.py
```

环境变量：

| 变量 | 说明 |
| --- | --- |
| `PORTAL_ACCOUNT` | 学号（必填） |
| `PORTAL_PASSWORD` | 校园网密码（必填） |
| `PORTAL_ISP` | 运营商下拉框的值，默认 `@cmcc` |
| `PORTAL_URL` | 认证页地址，默认 `https://p.njupt.edu.cn/a79.htm` |
| `CHROMEDRIVER_PATH` | chromedriver 路径，默认从 `PATH` 查找 |

> 脚本依赖认证页的 XPath，学校页面结构变化时需要同步调整。

---

## 工作原理 / How it works

1. 以 STA 模式连接路由器，等待获取 IP。
2. 定时请求 `connect.rom.miui.com` 等 `generate_204` 地址：
   - 返回 `204` → 外网正常；
   - 返回 `3xx` 且 `Location` 带 `userip=` → 被门户劫持，取出本机校园网 IP。
3. 若探测拿不到 IP，则抓取门户页面 `a79.htm`，解析其中的 `v46ip` / `userip`。
4. 按 `HTTPS → 内网 HTTP → 域名 801` 顺序调用 `eportal/portal/login`。
5. 解析返回 JSON 的 `result`：`1` 视为成功，随后二次探测确认联网。
6. 失败则指数退避（30s 起，最长 300s）重试。

---

## 免责声明 / Disclaimer

- 本项目与南京邮电大学及 Dr.COM 无任何关联。
- 请勿使用他人的账号或凭据，请勿用于任何违反校规校纪或法律法规的用途。
- 使用本项目的风险由使用者自行承担。

---

## License

[MIT](LICENSE)
