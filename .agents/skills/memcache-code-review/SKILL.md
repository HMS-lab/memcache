---
name: memcache-code-review
description: "当用户要求 MemCache 代码审查、变更检查或新增代码检查时使用。按本项目已有的 docs/zh/c_cpp_naming.md、.clang-format、.pre-commit-config.yaml、pre-commit/pyproject.toml、script/run_ut.sh、docs/zh/SECURITYNOTE.md 和 API/安装文档检查变更。"
---

# memcache-code-review — 代码审查

## 目标

对新增或变更代码进行审查，确认变更符合本仓库已有规范、脚本和文档约束，并指出可能影响构建、测试、接口文档或安全说明的问题。

## 依据

审查只使用本项目已有依据：

- C/C++ 命名、魔法数字、测试命名：`docs/zh/c_cpp_naming.md`。
- C/C++ 格式化：`.clang-format` 和 `.pre-commit-config.yaml`。
- Python 检查：`pre-commit/pyproject.toml`。
- UT 和覆盖率门禁：`script/run_ut.sh`。
- 安全说明：`docs/zh/SECURITYNOTE.md`。
- 安装、配置、API 文档：`docs/zh/install_whl.md`、`docs/zh/install_run.md`、`docs/zh/memcache_config.md`、`docs/zh/memcache_c_api.md`、`docs/zh/memcache_c++_api.md`、`docs/zh/memcache_python_api.md`、`docs/zh/memcache_restful_api.md`。

## 范围限定

- 重点审查新增或变更的代码行，不要求全文件重构。
- 旧代码存在同类问题时可以简要提示，但不要扩大修改范围。
- 建议应优先沿用项目现有宏、日志、错误码、命名和脚本。

## 审查要点

### 1. 命名和魔法数字

- 文件名、类型、函数、变量、常量、宏、枚举、测试文件、Mock 文件按 `docs/zh/c_cpp_naming.md` 检查。
- 除 `0` 和 `-1` 等惯用值外，具有独立语义的数字必须提取为命名常量或枚举值。
- 测试代码也要检查魔法数字，尤其是端口、重试次数、等待次数、超时时间、倍率和阈值。

### 2. 格式化和静态检查

- C/C++ 行宽、缩进、括号和格式化行为以 `.clang-format` 与 `.pre-commit-config.yaml` 为准。
- Python 行宽、Ruff、Pylint、Bandit 配置以 `pre-commit/pyproject.toml` 为准。
- 如需给出验证建议，优先使用 `TARGET_BRANCH=develop bash script/ci-pre-commit-pr.sh` 或 `pre-commit run --files ...`。

### 3. 错误处理和日志风格

- 错误码和成功码沿用本项目已有语义，例如 `MMC_OK`、`MMC_ERROR`、`MMC_NOT_INITIALIZED`、`MMC_INVALID_ARGUMENT`、`MMC_UNMATCHED_KEY`。
- 错误分支应优先沿用本项目已有宏和日志风格，例如 `MMC_VALIDATE_RETURN`、`MMC_ASSERT*`、`MMC_LOG_ERROR`。
- 发现新增错误路径完全缺少可定位失败原因、返回码或关键上下文时，按风险指出，但不要引入项目中不存在的新日志框架或字段。

### 4. 测试和覆盖率

- C++ UT 以 `script/run_ut.sh` 为主要入口。
- 覆盖率门禁以脚本为准：行覆盖率不少于 70%，分支覆盖率不少于 40%。
- 新增 C++ 测试文件命名使用 `*_test.cpp`；存量 `test_*.cpp` 文件不要求仅因命名规则而修改。
- Python 测试如依赖 Ascend/NPU、MetaService、mock server 或 K8S 环境，未运行时必须明确说明。

### 5. 文档同步

- C API 变更检查 `docs/zh/memcache_c_api.md`。
- C++ API 变更检查 `docs/zh/memcache_c++_api.md`。
- Python API 变更检查 `docs/zh/memcache_python_api.md`。
- REST/MetaService 行为变更检查 `docs/zh/memcache_restful_api.md`。
- 安装、配置、环境变量或安全行为变更检查 `docs/zh/install_whl.md`、`docs/zh/install_run.md`、`docs/zh/memcache_config.md`、`docs/zh/SECURITYNOTE.md`。

### 6. 安全说明

- TLS、证书、私钥、端口范围、运行用户和文件权限相关变更，以 `docs/zh/SECURITYNOTE.md` 为检查依据。
- 不建议输出未脱敏的私钥、证书口令、token、完整配置值、完整环境变量 dump 或原始缓存/共享内存数据。

### 7. 死锁与并发锁序

- **锁层级**。先获取外层容器或分片锁，再获取内层对象或条目锁。持对象锁或其他内层细粒度锁时，禁止直接或间接调用可能获取外层锁的接口，如 `Erase`、`Insert`、`Find`、`Update`、`Iterate*`。查询接口也要追到实现确认锁模式。例如，`IterateIf` 在分片读锁内调用扫描回调并等待对象锁时，持同一对象锁调用 `Erase` 等待分片写锁会形成 AB-BA 循环等待。
- **条件回调与锁所有权**。跨层级修改时，保持原对象存活，先释放对象锁，再调用 `EraseIfEmpty` 等由容器持分片锁执行的条件接口。在回调内确认 key 仍映射到原对象，再获取对象锁，并在锁内重新校验判空等条件。条件成立时，对象锁应覆盖容器实际修改。逐条检查正常返回、key 不存在、对象被替换、条件失败、提前返回和异常路径。若调用方要求退出时持有对象锁，而回调未取得该锁，应在分片锁释放后恢复对象锁。按实际持锁状态（如 `owns_lock()`）恢复，覆盖适用的异常退出路径，避免重复加锁或漏解锁。
- **同锁重入与读写升级**。追踪辅助函数、虚函数和回调中的间接加锁，检查同一线程是否再次获取同一个非递归锁，或持有分片读锁时调用会获取同一分片写锁的接口。根据锁实例、对象别名和 key 对应的分片确认是否为同一把锁。
- **持锁范围与阻塞操作**。检查同步 RPC、网络或磁盘 I/O、无超时的条件变量等待、`future.get()`、`join()` 和跨模块回调。核对等待是否释放关联锁，以及被等待线程或回调是否仍需要当前线程持有的其他锁。将可移出的阻塞操作移到锁外。
- **退出路径与验证**。优先使用 RAII 锁守卫，核对手动 `unlock()` / `lock()` 和所有提前 `return`、错误处理与异常路径。关键失败路径缺少操作阶段、必要的脱敏 key 或分片定位信息时，按风险指出并沿用项目现有日志宏。检查相关 UT 是否覆盖扫描与回滚或失败清理并发、同 key 对象替换、条件变化及返回时的锁所有权，按现有 `script/run_ut.sh` 入口说明可验证项。

**静态扫描高危信号**

- 从变更函数及相关调用方搜索 `lock_guard`、`unique_lock`、`shared_lock`、`MmcReadGuard`、`MmcWriteGuard`、`ReadLock`、`WriteLock`，圈定持锁区间，关注多个锁守卫嵌套、手动解锁重锁以及守卫经引用或移动跨函数的情况。
- 在持锁区间标记容器写入和查询、回调调用以及阻塞操作，追到具体实现和回调体，记录锁实例或分片、读写模式和持锁调用位置。将锁序与扫描、回滚和异常清理路径对照。报告时给出触发条件与对应行号，AB-BA 问题应列出两条持锁调用链。

## 输出格式

发现问题时，按严重程度排序：

```markdown
### 问题位置
`文件路径:行号`

### 问题
说明违反了本项目哪个已有规范、脚本或文档约束。

### 建议
给出最小修改建议，并说明依据文件。
```

没有发现问题时，说明已检查范围、依据文件和未运行的验证项。

## 原则

- 不新增本仓库没有的门禁规则。
- 不为了满足规则做无关重构或大范围格式化。
- 不把未运行的 UT、硬件验证、K8S 验证或性能验证描述为通过。
