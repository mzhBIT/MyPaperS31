# MyPaper RSS 服务

群晖定时从 IT之家、华尔街见闻、少数派及澎湃新闻采集，将正文、分类和图片来源存进 SQLite。MyPaper 从群晖公网 HTTPS 地址取列表和正文。服务默认每 15 分钟拉取，每源保留最近 120 篇。源站临时失败时继续提供上次成功的数据。原订阅只有简短摘要时，服务会尝试从对应站点提取正文，每轮每源最多尝试四篇。少数派的公开 RSS 提供摘要，服务会从原网页的正文区域补全正文和配图。每轮最多补抓 12 篇，包括此前只缓存了摘要的文章。提取失败时提供已有内容，一小时后可再次尝试。澎湃新闻从官网「要闻精选」读取公开文章列表，再提取正文和配图。未命中其他主题的澎湃文章归入「时事」。合并订阅会保留逐篇文章来源，供设备在文章列表显示。

## 群晖导入与公网部署

1. 在 File Station 创建 `docker/mypaper-rss`，上传本目录中的 `compose.yaml`、`sources.json`、`.env.example`。把 `.env.example` **复制**为 `.env`。项目中已有 `.env` 时保留自己的配置。确认文件名是 `.env`，以及 `compose.yaml`、`.env`、`sources.json` 在群晖项目根目录的同一层。若需要从源码构建，把这个目录的其他文件一并上传。
2. 在电脑用以下命令生成令牌。运行两次，第一次填到 `RSS_API_TOKEN`，第二次填到 `RSS_FEED_KEY`。设备在在线设置中填入 API 令牌，用于读取分类目录和提交新订阅源。群晖使用独立的 `RSS_FEED_KEY` 生成文章和图片链接。

   ```powershell
   python -c "import secrets; print(secrets.token_hex(32))"
   ```

3. 在 **Container Manager → 映像 → 导入**，选择交付的 `mypaper-rss-reader-1.7.1-amd64.tar.gz`。也可以通过 SSH 执行 `sudo docker load -i mypaper-rss-reader-1.7.1-amd64.tar.gz`。该包适用于 x86-64 群晖。ARM 群晖需要构建同架构镜像，在已启用 SSH 的群晖项目目录执行以下命令。也可用它在 x86-64 群晖从源码构建。

   ```sh
   sudo docker compose -f compose.yaml -f compose.build.yaml build rss-reader
   ```

4. 在 **Container Manager → 项目 → 新增**，路径选 `docker/mypaper-rss`，来源选上传的 `compose.yaml`，启用项目。首轮采集成功时容器日志会为采集成功的订阅源显示 `feed updated`。数据库和图片写到 `rss-data` 命名卷。更新镜像后重建项目时保留该卷。
5. 用群晖现有的 **SakuraFrp 套件**建一个 RSS 专用 **TCP** 隧道，将本地地址填为 `127.0.0.1`、本地端口填为 `8093`，打开「自动 HTTPS → 自动」，绑定独立 `nyat.app` 子域名并启用隧道。若 frpc 运行在另一容器或另一台机器，将 `RSS_BIND_ADDRESS` 改为 NAS 的局域网 IP，并把本地地址填成该 IP。群晖与隧道之间使用 HTTP，公网端使用 HTTPS。小红书原来的 `8091` 隧道可继续使用。 [SakuraFrp 子域绑定](https://doc.natfrp.com/bestpractice/domain-bind.html)
6. 把隧道日志给出的域名和**实际远程端口**填到 `.env` 的 `RSS_PUBLIC_BASE_URL`，例如 `https://你的域名.nyat.app:远程端口`，并重建或重新部署项目以加载修改过的环境变量。该设置供 RSS 2.0 的群晖图片地址使用。新版 API 的群晖图片路径为相对地址。
7. 换到手机移动网络或电脑手机热点验证。先打开 `/v1/health`，再用带令牌的请求检查三个源，并打开一篇带图文章。以下命令在 PowerShell 执行。

   ```powershell
   $rssBase = Read-Host 'RSS 公网 HTTPS 地址'
   $rssToken = Read-Host 'RSS_API_TOKEN'
   $rssHeader = @{ Authorization = "Bearer $rssToken" }
   Invoke-RestMethod "$rssBase/v1/health"
   (Invoke-RestMethod "$rssBase/v1/catalog" -Headers $rssHeader).sources |
       Format-Table id, name, checked_at, updated_at, error
   $rssList = Invoke-RestMethod "$rssBase/v1/items?limit=12&images=nas" -Headers $rssHeader
   $rssList.items | Format-Table title, source, category, published_at
   $rssArticle = $rssList.items | Where-Object cover_media | Select-Object -First 1
   if ($rssArticle) {
       Invoke-RestMethod "$rssBase/v1/items/$($rssArticle.id)?images=nas" -Headers $rssHeader
       Invoke-WebRequest ($rssBase + $rssArticle.cover_media.jpeg) -Headers $rssHeader -OutFile rss-test.jpg
   }
   ```

`/v1/health` 返回 200 只表示隧道与容器可达。`catalog` 中的 `updated_at` 有值且列表有内容才表示采集已成功。图片直连只需请求详情中的 `cdn_url`，该请求不携带 NAS 令牌。部分源站可能限制直连，遇到这种图片可切到群晖路线。

### 创建项目时提示变量插值失败

旧版配置可能报 `error while interpolating services.rss-reader.environment.RSS_API_TOKEN`。Compose 在创建容器前没有读到非空令牌就会报这个错误。更新项目目录里的 `compose.yaml`，新版使用 `env_file` 直接读取同目录的 `.env`。已有镜像可直接使用。

确认 `.env` 中的 `RSS_API_TOKEN=` 等号后有生成的 64 位小写十六进制串。如果界面仍读取不到配置，在群晖 SSH 中进入包含这三个文件的目录再部署。`config -q` 只检查配置，避免把令牌打印到终端。

```sh
cd /volume1/docker/mypaper-rss
sudo docker compose --env-file .env -f compose.yaml config -q
sudo docker compose --env-file .env -f compose.yaml up -d
```

把 `/volume1` 替换成实际存储空间。已有项目时，从同一项目目录运行，保持与 Container Manager 一致的项目名称。

## 从旧版本升级

导入 1.7.1 镜像后，把现有项目内的 `compose.yaml` 替换为本版，已有 1.6.0 或 1.7.0 配置时继续使用原来的 `sources.json`。若从更早版本升级，可以合入新版的澎湃新闻源和「时事」分类。如果 `.env` 里显式配置了 `RSS_IMAGE`，将其更新为 `mypaper/rss-reader:1.7.1`。沿用群晖上的 `.env`、项目名称、数据卷和 SakuraFrp 地址。原项目是 `rss` 时，可进入其目录运行下方命令。Container Manager 中也可以重新部署同一项目。

```sh
sudo docker compose -p rss --env-file .env up -d --force-recreate rss-reader
```

1.7.1 修复了缺少 XML 编码声明的 UTF-8 订阅被误解码的问题。首次启动会重新拉取当前订阅，修正上游仍在返回的条目标题。

从设备已添加的订阅直接进入。新版固件在列表末尾上滑时取下一批旧消息，列表顶部下滑时重新查看群晖已经采集到的最新消息。上游仍由群晖按采集间隔拉取。

在新固件的「设置 → 应用配置 → RSS 新闻」选择图片加载方式。默认走「群晖灰度」，可切换到「群晖 JPEG」或「源站直连」。RSS 新闻把此设置应用到 MyPaper 的群晖订阅，覆盖订阅 URL 手填的 `images` 和 `format`。第三方 RSS 地址继续使用原来的图片链接。旧群晖镜像忽略 `format` 并返回 JPEG。新版镜像收到 `format=gray4` 时返回 G4Z1 图片地址，设备请求实际内容区尺寸，下载到新闻图片缓存后按需解压，接口下载失败时回退 JPEG。

## 正文排版

本地和在线阅读共用设备的排版引擎。群晖详情保留段落、标题、换行和图文顺序，并支持原文的粗体、斜体、字号和段落对齐。图片模式继续由设备设置选择。群晖从订阅 HTML 或网页正文中保留语义标签与受支持的内联样式。外部样式表与网页组件由源站浏览器处理。

更新后继续使用原来的 `rss-data` 数据卷。群晖会重新读取当前订阅内容，并在后续采集时分批更新能够重新提取的旧正文。源站暂时不可用时继续显示已有缓存。

从源码升级时，把本目录的服务器文件上传到原群晖项目目录，然后用现有 `.env` 和项目名称重建服务。以下命令以项目名 `rss` 为例。

```sh
sudo docker compose -p rss --env-file .env -f compose.yaml -f compose.build.yaml up -d --build rss-reader
```

## 设备在线新闻

在设备「设置 → 应用配置 → RSS 新闻」填入群晖的公网 HTTPS 服务地址和 `RSS_API_TOKEN`，选择图片加载方式并保存。服务地址只包含协议、域名和公网端口，例如 `https://reader.example.com:18593`。群晖仍需配置 `RSS_FEED_KEY` 和 `RSS_PUBLIC_BASE_URL`，用于生成文章和图片链接。

新闻首页下方的「本地」显示设备直接读取的订阅。「在线」从群晖读取分类目录。「所有条目」按发布时间合并所有来源，其他条目只显示该分类的文章。以前加入本地列表的群晖订阅地址继续保留在 SD 卡的 `rss.txt`，新首页通过在线设置访问群晖。

在「在线」页点「＋」输入公开的 RSS 或 Atom 地址。群晖实际抓取并解析到可读条目后，把源和首批文章一同写入原有数据卷，并在后续定时采集中继续更新。新源使用订阅标题，优先按分类关键词归类，未命中时放入「时事」。失败时设备显示采集或解析失败，群晖日志中的 `feed validation failed` 会记录来源域名、ID 和错误。需要特殊规则时，可在服务器端按 `sources.json` 中的澎湃新闻示例注册采集格式，并在 `feeds.py` 中实现相应解析。

## 兼容订阅链接

在设备「新闻 → ＋」手动添加下列地址。把 `BASE` 换成公网 HTTPS 地址，`KEY` 换成 `RSS_FEED_KEY`。RSS 地址默认走群晖图片，末尾加 `?images=source` 可切源站直连。

| 阅读方式 | 地址 |
| --- | --- |
| 全部订阅源按时间合并 | `BASE/rss/KEY/all.xml` |
| IT之家 | `BASE/rss/KEY/source-ithome.xml` |
| 华尔街见闻 | `BASE/rss/KEY/source-wallstreetcn.xml` |
| 少数派 | `BASE/rss/KEY/source-sspai.xml` |
| 澎湃新闻 | `BASE/rss/KEY/source-thepaper.xml` |
| 时事 | `BASE/rss/KEY/category-current_affairs.xml` |
| 科技 | `BASE/rss/KEY/category-technology.xml` |
| 财经 | `BASE/rss/KEY/category-finance.xml` |
| 历史 | `BASE/rss/KEY/category-history.xml` |
| 人文 | `BASE/rss/KEY/category-humanities.xml` |
| 政治 | `BASE/rss/KEY/category-politics.xml` |

兼容输出默认最近 10 条，并将 RSS 2.0 XML 控制在 240 KiB 内，满足当前固件的 256 KiB 接收上限。长文集中时会减少条数。 新版固件使用同一个订阅地址加 `brief=1` 获取标题、时间和游标。下一批传回 `mypaper:nextCursor`，打开文章时通过同一地址加 `article=文章GUID` 按需取正文。RSS 2.0 客户端使用原地址时仍会收到包含正文的 RSS XML。兼容订阅地址可供外部 RSS 客户端使用。主题由标题和订阅源标签的关键词判定，再使用各源默认分类。暂时没有匹配文章时，相应主题为空。关键词和来源可在 `sources.json` 编辑，重启容器加载。

群晖优先保留原网页宽高，并在后台读取图片头验证尺寸。已缓存的文章也会逐步补齐宽高。在设备打开文章时，群晖直接返回已知尺寸，设备据此留出图片位置。当前页的缺图优先下载，同页集中补刷一次。后台按页继续预取后续图片，跳过纯文字页。尺寸暂缺时设备使用固定占位，并保持原有分页。每篇群晖返回最多 12 张去重图片，新固件可以全部识别。第三方 RSS 最多识别 32 张。

通用 RSS 2.0 客户端的 `images=nas` 默认返回 JPEG。`format=gray4` 适用于能够解码 G4Z1 的客户端。兼容图片路径为 `/rss/<RSS_FEED_KEY>/media/<id>.gray4`，同一路径也支持 `.jpg` 和 `width`、`height` 参数。

## 新版固件接口

除 `/v1/health` 外，`/v1/` 请求都带 `Authorization: Bearer <RSS_API_TOKEN>`。`POST /v1/sources` 验证并添加订阅源。RSS 链接提供文章和图片读取。API 字段 `source` 和 `category` 返回稳定 ID，显示名称从 `catalog` 取。

| 请求 | 用途 |
| --- | --- |
| `GET /v1/health` | 公网和容器连通性检查 |
| `POST /v1/sources` | 使用 API 密钥提交 `{"url":"..."}`，验证成功后保存 |
| `GET /v1/catalog` | 分类、文章数、来源和各源最近采集状态 |
| `GET /v1/items?category=technology&order=newest&limit=12` | 所有源合并后按发布时间排序。可选 `source`、`category`、`order=newest\|oldest`、`images=nas\|source` |
| `GET /v1/items?cursor=...` | 将上一页的 `next_cursor` 原样传回并保留过滤和排序。值为 `null` 表示已到最后一页 |
| `GET /v1/items/{id}?images=nas` | 详情，附带 `body`、保留换行和图片位置的 `body_html`、`image_media` |
| `GET /v1/media/{id}.jpg` 或 `GET /v1/media/{id}.gray4` | 从群晖取 JPEG 或与小红书一致的 `G4Z1` 压缩 4 位灰度。可传 `width`、`height`，范围 1～1400，默认 684×1216 |

列表没有正文，包含 `id`、`title`、`source`、`category`、`published_at`（Unix 秒）、`link`、`cover_media`。发布时间相同用文章 ID 排定顺序。缺少来源时间时采用首次采集时间。图片对象同时返回 `cdn_url`、`jpeg` 和 `gray4`，`url` 取当前模式的首选地址。图片由群晖首次按需下载、缩放、转码并缓存，缓存上限 128 MiB。

## 本地验证和导出镜像

```sh
python -m pip install -r requirements.txt
python -m unittest -v test_server
docker build --platform linux/amd64 -t mypaper/rss-reader:1.7.1 .
docker save mypaper/rss-reader:1.7.1 | gzip > mypaper-rss-reader-1.7.1-amd64.tar.gz
```
