# zeta-framework

**通用框架**：通用框架层（对象运行时）：Contract/Document/Delta 与 SQLite Store、清单加载与自研文件监视、进程内与进程外双轨宿主、扩展 C ABI 与 SDK、配置调和与事务重载、可观测门面与资源注册机制。

> 状态：初始化阶段，尚无可构建发布物。本仓为独立仓库，由主仓在验收后以 Git submodule 钉版引入组装；执行计划与任务分解以本仓任务文档维护。

## 功能

- 对象层与 Store（含 schema 迁移接口）
- 清单分区、变体选择、双轨加载与加载五态
- C ABI 按名解析、六类贡献登记、初始化分层、SDK
- 配置调和、事务重载、日志门面与资源注册机制

## 非范围

- Agent 主循环与会话语义（在 zeta-agent-framework）
- 内置工具实现、模式装配与前端（主仓应用层）

## 快速开始

首个标签发布前，下游仓库以下列目标方式接入本仓（接口以首个标签冻结的公共头为准）：

```cmake
find_package(zeta-framework REQUIRED)
target_link_libraries(your_target PRIVATE zeta_framework)
```

## 构建与测试

CMake presets 由 bootstrap 任务建立；目标命令如下，建成后以 preset 为准：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

- 跑单个测试：`ctest --test-dir build -R <pattern>`
- 质量门：测试计数棘轮（只增不减、零未登记跳过）、ASan/UBSan 构建常绿。

## 依赖关系

| 关系 | 内容 |
| --- | --- |
| 上游 | zeta-runtime |
| 下游 | zeta-agent-framework、zeta-providers、主仓应用层 |
| 第三方 | SQLite3（官方发布包镜像 submodule 锁定，CI SHA-256 对照官方哈希） |

- 第三方只经 Git submodule 按锁定提交引入，禁止 FetchContent 与构建期下载。
- 许可证红线：GPL、LGPL、AGPL、MPL 一律先找替代、无替代则自研。

## 开发

参与开发（含 AI 智能体）先读本仓 `AGENTS.md`：它规定了命令、风格、测试与不可逾越的边界。

## 许可证

MIT，见 `LICENSE`。版权持有人行待确认后定稿。

