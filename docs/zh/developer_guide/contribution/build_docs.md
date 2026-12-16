# 本地构建 MkDocs 文档服务

本文档说明仓库内 **MkDocs** 的布局、本地预览与静态构建方式，以及在 **`docs/zh`** 下新增/修改 Markdown 页面时需要同步修改的配置（尤其是 **`docs/zh/.nav.yaml`**）。

站点入口配置在仓库根目录的 **`mkdocs.yml`**（`docs_dir` 指向 **`docs/zh`**）。侧边栏导航不由 `mkdocs.yml` 中的 `nav` 字段维护，而是由 **`mkdocs-awesome-nav`** 插件读取 **`docs/zh/.nav.yaml`** 生成。

## MkDocs 相关目录结构

下文路径均以仓库根目录为基准。

```text
memcache/
├── mkdocs.yml                    # MkDocs 主配置（主题、插件、extensions、extra_css/js 等）
├── .readthedocs.yaml             # Read the Docs 在线构建（Python 版本、依赖安装、fail_on_warning）
├── requirements/
│   └── mkdocs.txt                # 文档构建专用 pip 依赖
├── .mkdocs/
│   └── hooks/                    # Build hooks such as on_page_markdown
├── docs/
│   └── zh/                       # MkDocs 的文档根目录（mkdocs.yml 中的 docs_dir）
│       ├── .nav.yaml             # 侧边栏导航树（awesome-nav）
│       ├── index.md              # 站点首页
│       ├── assets/               # Logos, favicons, site styles and scripts
│       │   ├── extra.css         # Additional global styles
│       │   └── mathjax.js        # MathJax settings
│       ├── source/               # 正文引用的图片等静态资源
│       ├── getting_started/      # 快速开始（概述、首跑、教程、FAQ）
│       │   ├── tutorials/        # 教程（features/特性教程、models/模型案例、evaluation/评测）
│       │   └── FAQ/              # Frequently asked questions (one page per issue)
│       ├── user_guide/           # 用户指南
│       │   ├── feature_guide/    # 特性指南（含 DRAM+SSD多级池化/ 子目录、KvEvent加密配置指南）
│       │   ├── deployment_guide/ # 部署指南（HA 高可用、扩缩容、机型适配）
│       │   └── monitoring/       # 监控运维
│       ├── developer_guide/      # 开发者指南
│       │   ├── design_documents/ # 设计文档
│       │   └── contribution/     # 贡献指南（含本地构建文档）
│       └── community/            # 社区（社区首页、版本规划、版本说明）
└── site/                         # mkdocs build 默认输出目录（通常勿提交版本库）
```

说明要点：

- **正文 Markdown** 一律放在 **`docs/zh/`** 下（含子目录）；MkDocs 只会把该目录树当作文档源扫描（再配合 `.nav.yaml` 决定导航）。
- **`docs/zh/assets/`** contains static site resources. MkDocs copies them to the output directory during the build.
- Register the Python files in **`.mkdocs/hooks/`** under **`hooks:`** in **`mkdocs.yml`**. These files stay outside page navigation.

## 新增一篇 Markdown 文档时要做什么

1. **创建文件**
   在 **`docs/zh/`** 下选定分类目录（例如 `user_guide/`、`developer_guide/`），新建 **`*.md`**。路径应尽量与文档类型一致，便于检索与评审。

2. **更新导航（必选）**
   编辑 **`docs/zh/.nav.yaml`**，在合适的层级增加一行 **`显示标题: 相对 docs/zh 的路径`**。
   - 仅新增文件而不改 `.nav.yaml` 时，页面可通过 URL 直达（若未被插件排除），但**侧边栏不会出现**，也容易在门禁链接检查中与「文档入口不一致」。
   - 同级条目顺序即为侧边栏顺序；多级目录使用 YAML 嵌套（见下一节）。

3. **自查链接与锚点**
   - 站内页面链接建议使用 **相对于 `docs/zh` 的路径**，例如 **`/user_guide/quick_start.md`**（与 MkDocs/Material 的文档根解析一致），或与当前文件相对的 **`deployment/k8s/config_reference.md`**。门禁 **`link-validity-check`** 常以 **`docs/zh`** 为基准校验本地 Markdown 链接，避免出现仓库根路径、`../../../examples/...` 等无法在站点内解析的目标。
   - 可使用 **`mkdocs serve --strict`** 或 **`mkdocs build --strict`**，将链接失效、缺失锚点等告警暴露出来。

4. **可选：配图与其它静态文件**
   Reference images and other files under **`docs/zh`** relative to the current Markdown file. During the build, **`.mkdocs/hooks/img_width.py`** converts supported HTML `<img width="...">` tags to Material attribute syntax.

## 导航配置（`.nav.yaml`）

插件 **`mkdocs-awesome-nav`** 读取 **`docs/zh/.nav.yaml`**，顶层一般为：

```yaml
nav:
  - 首页: index.md
  - 某分组标题:
      - 子页面标题: path/under/docs_zh.md
      - 更深分组:
          - 条目: nested/page.md
```

规则摘要：

- **键（左侧中文）**：侧边栏展示标题。
- **值（右侧路径）**：相对于 **`docs/zh`** 的 Markdown 路径，使用 **`/`** 分隔，**不要**写 **`docs/zh/`** 前缀。
- **嵌套**：用 **`某分组标题:`** 下一层缩进的列表表示多级目录；只有叶子节点需要绑定 **`*.md`** 文件。

新增文档后，把对应条目加到最接近的分类下即可；无需修改 **`mkdocs.yml`** 中的 `nav`（本仓库未使用该字段维护导航）。

## 环境与钩子说明

### 环境要求

- **Python**：建议 **3.11**（与 **`.readthedocs.yaml`** 在线构建一致）。
- **依赖清单**：**`requirements/mkdocs.txt`**，主要包括 **`mkdocs`**、**`mkdocs-material`**、**`mkdocs-awesome-nav`**、**`mkdocs-glightbox`**、**`mkdocs-git-revision-date-localized-plugin`**、**`mkdocs-minify-plugin`**、**`pymdown-extensions`**。
- **Hooks** in **`.mkdocs/hooks/`** at the repository root are enabled under **`hooks:`** in **`mkdocs.yml`**.
    - **`github_admonition.py`**：把 GitHub/Obsidian 风格的 **`>[!NOTE]`** / **`> [!NOTE]`** 引用块转成 pymdown 的 **`!!! note`**，便于 Material 渲染提示框；引用块内若嵌套 **` ``` `** 代码围栏，请避免 **`>` 与围栏之间多空格**，以免闭合围栏错位导致 **`#` 注释行被当成 Markdown 标题**。
    - **`img_width.py`**：把 **`<img src="..." width="...">`** 转为 **`![](){ width="..." }`** 以便控制宽度。

### 编写提示（易踩坑）

- **围栏代码语言**： fenced 代码块语言标识请使用 Pygments 支持的名称（例如纯文本使用 **`text`**，不要使用 **`Plain Text`**）。
- **Material 专有语法**：源码中的 **`!!! note`** 仅在 MkDocs 中渲染；若希望 GitHub 等通用预览也可读，可优先使用 **`>[!NOTE]`** 交给钩子转换（避免仅两个空格之类的「装饰缩进」贴在 **`>[!NOTE]`** 前，否则可能影响解析）。
- **`extra_css` and `extra_javascript`** in **`mkdocs.yml`** use paths relative to **`docs/zh`**. The current paths are **`assets/extra.css`** and **`assets/mathjax.js`**.

## 安装依赖

在仓库根目录执行：

```shell
pip install -r requirements/mkdocs.txt
```

## 启动本地实时预览

Step 1：在项目根目录执行以下命令启动 MkDocs 本地服务（会监听文件变更并热重载）：

```shell
mkdocs serve
```

Step 2：启动成功后，终端将输出类似以下信息：

```text
INFO     -  Building documentation...
INFO     -  Cleaning site directory
INFO     -  Documentation built in 1.23 s
INFO     -  [12:00:00] Watching paths for changes
INFO     -  [12:00:00] Serving on http://127.0.0.1:8000/
```

Step 3：在浏览器中访问终端给出的地址即可预览文档（若配置了多语言或版本路径，请以实际输出为准）。

> [!NOTE]说明
>
> * **`mkdocs serve`** 默认监听 **`8000`** 端口。若该端口被占用，可通过 **`-a`** 指定其它地址端口，例如 **`mkdocs serve -a 127.0.0.1:8080`**。
> * 想在本地尽早发现链接/锚点等问题，可加 **`--strict`**：**`mkdocs serve --strict`**。Read the Docs 当前配置为 **`fail_on_warning: false`**（见 **`.readthedocs.yaml`**），但本地仍可主动开启以减少静默错误。

## 静态构建（产出可发布站点）

如需生成可托管到静态服务器（如 Nginx、对象存储）的站点产物：

```shell
mkdocs build
```

产物默认输出到仓库根目录的 **`site/`**。可将告警视为错误：

```shell
mkdocs build --strict
```

在线文档构建流程见 **`.readthedocs.yaml`**（使用 **`requirements/mkdocs.txt`** 安装依赖并读取根目录 **`mkdocs.yml`**）。

## 常见问题

### 依赖安装失败

若 **`pip install`** 过程中出现依赖冲突或安装失败，建议使用虚拟环境隔离：

```shell
python -m venv .venv_mkdocs
source .venv_mkdocs/bin/activate
pip install -r requirements/mkdocs.txt
```

### YAML 解析报错或 `!!python/name:` 标签异常

**`mkdocs.yml`** 中 **`pymdownx.superfences`**、**`pymdownx.emoji`** 等扩展使用了 **`!!python/name:`** YAML 标签，与 PyYAML **`safe_load`** 不兼容。**`pre-commit`** 里的 **`check-yaml`** 已对 **`mkdocs.yml`** 做 **`exclude`**（见仓库 **`.pre-commit-config.yaml`**）；本地其它 YAML 校验若报警告，可对 **`mkdocs.yml`** 同样排除。

### 导航没有按预期更新

本仓库导航由 **`docs/zh/.nav.yaml`** 驱动。新增页面后请在该文件中补充条目并核对 YAML 缩进；保存后重新 **`mkdocs serve`** 即可刷新侧边栏。

### `extra.css` / `mathjax.js` 预览 404

If requests for **`assets/extra.css`** or **`assets/mathjax.js`** return **404**, check the files in **`docs/zh/assets/`** and the paths relative to **`docs/zh`** in **`mkdocs.yml`**.

### 站内链接门禁报错「本地路径无法访问」

门禁常以 **`docs/zh`** 为根解析 Markdown 中的本地链接。请避免指向 **`docs/zh`** 之外的 **`*.md`**（除非改为站内路径或将内容纳入 **`docs/zh`**）；跨仓库示例目录的说明可放在 **`examples/`** 并由正文给出仓库内路径文字说明，或使用 **`repo_url`** 上的浏览链接。
