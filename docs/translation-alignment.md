# 翻译对齐处置（切片 A）

本文件登记切片 A 各 F 条目的处置：对齐 TS 可观察行为、C++ 适配差异、
以及登记为 C++ 扩展待总监批准的设计。依据为只读审计条目（F-01~F-10）
与其指向的 TS 模块；实现只按其行为描述。

## F-01 Context/Fiber 契约

已对齐：

- 键身份：define_key 每次调用新建唯一身份（同一描述的两个键互不相通），
  显示名带 "@" 前缀，支持 "@namespace/name" 形式。
- realm：fork() 共享绑定存储并切换 realm；事件按 realm 分桶。
- get/set/provide 的 Disposer 语义：set() 返回恢复型 Disposer（TS set 的
  逆操作，无条件恢复捕获的旧绑定）；provide() 的逆操作做身份校验，后续
  覆盖不会被旧 Disposer 撤销。
- view()/proxy() 为活读视图；accepts() 为精确版本门（空接受集表示不门控）。
- context-registry：Registry 的 compose/fallback/errors/watch/compare 已实现
  （贡献按比较器有序插入；watcher 异常入 errors 不外抛；compose 异常回退
  fallback 并记录；贡献 Disposer 只删除同一项）。

C++ 适配/未译项（登记）：

- use()/ContextFiber、isolate()/intercept()、notify-drain、
  createCompatAccessor 未在本切片。runtime 的 FiberContext 仅暴露 effect，
  没有 get/set/isolate/intercept/provide 与 fiber 值，逐语义搬运需要改
  runtime 契约，登记为后续任务。
- FiberId 在 runtime 为 uint64_t、TS 为 string；Context 以自己的 uid 字符串
  描述宿主身份，未改 runtime 类型。
- get 的 strict=false 变体由返回 optional 的 get()/has() 表达。

## F-02 Events

已对齐：

- 五模式 emit/parallel/serial/bail/waterfall 与 scope 过滤；逐监听器异常
  隔离（emit/parallel 记录后继续，serial/bail/waterfall 记录后中止）。
- serial 在首个 defined 返回值处停止并写入 EmitResult::value；bail 以
  bailed 标记首个 defined 返回值，false/null 不算 defined。
- waterfall 的 next() 只替换后续监听器收到的载荷且只可调用一次；监听器
  返回值不短路，最终载荷为结果；二次 next() 与监听器异常中止链。
- emit 不再附加日志副作用（observability 的 emit_event 同样不落日志）。

C++ 适配：

- parallel 同步执行（TS 为 Promise.allSettled）：全量执行与聚合错误保留，
  异步交错不可表达。
- TS emit 忽略返回值而 C++ 收集 results/errors；作用域匹配上 TS 在未指定
  scope 时匹配全部监听器、指定时仅精确相等，C++ 以空监听 scope 为通配
  （为保留 realm 隔离）。登记为适配差异。

## F-03 Observability

已对齐：

- sink 单一事实源：set_sink 同时更新 logger 目标与内存视图；默认最低级别
  Debug（Trace 仅在显式降低阈值时可达）。
- LogMessage{fiber_uid,run_id,level,category,message,fields} 与 for_fiber；
  规则脱敏在消息与字段字符串上递归执行，含默认三条凭证规则与
  RedactorPlugin；set_redact_rules 失败保留旧规则。
- resolve_log_sink：规格形式（memory/stderr/file/otlp→file）与 TS 形状
  （endpoint+exporter+file；不可达端点落 file，可达端点导出失败回退 file）。
- ServicePlugin 三键与 noop；EffectBridge（handler 异常隔离、活动桥可恢复）
  与 spans_from_effect_meta；format_log_line 与 lazy_run_id。

C++ 适配/未译项（登记）：

- 无 OTLP HTTP exporter、span collector/pipeline、spool、metrics、context
  propagation；TS 的异步导出结果（!ok 回退）在同步 C++ 中以 exporter
  抛异常表达。
- runtime LogLevel 含 Trace（TS 无 trace 级）；保留为 runtime 既有枚举，
  默认阈值不暴露。

## F-04 assertions 与类型再导出

已对齐：轮询断言（布尔 probe 与快照 probe 两套，含 QUIESCENCE_TIMEOUT /
RESIDUE_DETECTED 诊断文本）；observeDispose 的调用计数与错误收集
（DisposeObserver 的 wrap/assert_once/invoke_once）；umbrella 头再导出
assertions、digest 与 extension_policy。

## F-05 清单四分区 / 变体 / 门控

处置：核心形态登记为 C++ 扩展待批准；三项边缘语义已对齐。

- 登记待批（C++ 扩展）：identity/libraries/include/exclude 四分区、
  标签全命中选变体（标签最多胜、同分先行）、host include 整体覆盖
  manifest include、exclude 恒胜。TS 侧依据：packages/framework 与
  packages/agent-framework/src/plugins 内 grep libraries 与 variant 为 0；
  最接近的版本选择是 packages/framework/src/objects/contract.ts 的
  accepts 版本映射。标签计数无 TS 出处，不冒充翻译。
- 已对齐：manifest_version 必填且必须等于 1（精确接受，对应 TS accepts
  精确匹配）；空字符串标签整变体丢弃并记诊断；摘要格式统一为 canonical
  sha256:<64 小写 hex> 加裸小写 hex 的显式双格式。
- capabilities 为审查门消费的元数据字段，不是第五分区。

## F-06 ExtensionPolicy 与摘要

已对齐：

- origin 五类命名与 TS 一致：builtin/user/project/remote/generated。
- builtin 先于全部门直接允许（TS BUILTIN）。
- 能力白名单先于摘要检查；默认能力白名单为 TS DEFAULT_EXTENSION_POLICY
  的 12 项。
- digestRequired 默认 true；未受信默认 deny，可配置为 sandbox（对应 TS
  untrusted: "deny" | "sandbox"）。
- 摘要 canonical sha256:<64 小写 hex>，兼容裸小写 hex；大写与其它形状
  拒绝（manifest 与 loader 同一口径）。
- 贡献数（200）与载荷（1 MiB）上限；loader 在进程内加载前执行审查门。

C++ 适配：扩展为二进制库，无 source 文本，maxSourceChars 不适用；origin
在 TS 是开放 union，C++ 枚举固定五类。

## F-07 五态与双轨记录

处置：五态登记为 C++ 扩展待批准；映射表与双轨统一查询已补齐。

- 登记待批（C++ 扩展状态机）：LoadState 五态
  Discovered/Loaded/Active/Skipped/Failed。TS 侧无此五态：插件状态为
  ACTIVE 与 FAILED 两态（plugins/manager.ts），HMR 状态同为两态
  （loader/hmr-types.ts），ReferenceState 为 live、loading、failed、
  denied、ended（objects/reference.ts），cordis 生命周期为六类
  （components/cordis/src/types.ts）。映射仅为近似对照，不宣称等价：
  Discovered 对应 loading 前的登记态，Loaded 与 Active 对应 live 的
  建立中与生效两段，Skipped 对应 denied 的配置面，Failed 对应
  failed 与 ended。
- 已对齐：宿主新增统一查询 tracked_records()，同一列表内以 in-process
  与 out-of-process 两轨显式标注；进程轨 ProcessRecord 保持独立类型名，
  不再以同枚举暗示已打通。
- Skipped 与 Failed 现共用 E-LOAD-01（按 IF-02 错误表），区分靠状态与
  reason 文本；是否拆分错误码登记为待裁决项。

## F-08 初始化分层

处置：分层门登记为 C++ 扩展待批准；三项修正已对齐。

- 登记待批（C++ 扩展）：InitLevel 四级与 raise_init_level 门控。TS 侧无
  InitLevel（grep 为 0），激活仅由 inject 协效应满足决定；本仓保留分层
  仅门控宿主服务就绪、绝不门控纤维激活（DR-01）。
- 已对齐：ABI 协商改为 accepts 精确匹配（插件 ABI 不在宿主接受集即以
  VERSION_MISMATCH 失败，不再永久 needs-restart 挂起）；级别未达的延迟
  改名 init_deferred 并与 needs_restart 并列建模；插件 init 调用移出
  加载器互斥范围（load 与 raise 两阶段，提交时原子校验），回调重入查询
  不再自锁。

## F-09 unload 静默确认竞态

已对齐：查零→摘除→shutdown 在同一临界区完成；closing 置位后 begin_call
拒绝；超时保留库并复位 closing。回归测试覆盖卸载期间 begin_call 阻塞且
最终被拒、卸载完成后记录回到 Discovered。

C++ 适配：等待在互斥内以 1ms 自旋；CallToken 释放只改原子计数。

## F-10 重复注册身份语义

已对齐：

- 清单重复登记（register_manifest_outcome）确定性 E-LOAD-01，且不覆盖
  旧记录与诊断。
- 已加载重复加载确定性 E-LOAD-01（PLUGIN_ALREADY_INSTALLED）。
- 组件重复定义返回 kReloadError。
- 贡献重复：不可替换项（replaceable:false / required:true）拒绝；跨所有者
  拒绝；同所有者替换并换新 generation；unregister_slot 仅删除同代
  （身份式撤销）。

C++ 适配：无 TS identityDisposer 类型，以 (owner, kind, name, generation)
四元组表达槽位身份。

## 偏差清单（汇总）

- F-01：use/ContextFiber、isolate/intercept、notify-drain、compat accessor
  未译，依赖 runtime 契约变更。
- F-02：parallel 同步；scope 通配语义与 TS 精确匹配不同；emit 返回结果集。
- F-03：无 OTLP HTTP exporter、span collector、spool、metrics、context
  propagation；LogLevel 保留 Trace。
- F-05/F-07/F-08：清单四分区、五态状态机、InitLevel 分层为 C++ 扩展，
  待总监批准。
- F-06：二进制扩展无 source 文本，maxSourceChars 不适用。
- F-09：等待在互斥内自旋。
- F-10：以四元组代替 identityDisposer。
