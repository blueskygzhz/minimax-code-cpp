# PTC 对齐计划

对照上游 `minimax-code`（v0.8.5，commit `787f87af`）：

- `packages/harness/src/agent-host/runner/ptc/`、`execution/ptc/`（worker、执行器、子调用、结果投影）
- `packages/agent-core/src/tools/ptc.ts`、`pi-turn-runner/ptc-tool-executor.ts`（批次时钟、调度入口）
- `packages/local-runtime-v2/assets/agents/_v2/PTC_TOOL_CALLS.md.hbs`（系统提示词段）

运行检查：

```bash
node parity/check.mjs            # 跑全部自动检查，列出未对齐项
node parity/check.mjs --strict   # 另外要求没有未对齐项，否则返回码非零
```

## 状态

状态只允许三种：`aligned`（已对齐并有验证）、`partial`（部分对齐）、`missing`（未实现）。
`check.mjs` 会读取本表，把非 `aligned` 的行列为未对齐项。

| id | 项 | 状态 | 验证 |
|---|---|---|---|
| P1 | 结构化返回缩短：四阶段、报告字段、截断通知 | aligned | S2：18 个上游用例逐字段一致 |
| P2 | 超限返回值整体落盘为 artifact | aligned | `ToolsTest.RunCodeOversizedReturnIsSavedWholeThroughTheArtifactWriter` |
| P3 | 系统提示词 PTC 段（三处文案按 C++ 行为调整，见 README） | aligned | S3 |
| P4 | 直接工具保持可见；子工具直接调用的参数修复与提醒 | aligned | S3（提醒拼入结果文本，上游为独立内容块，语义相同） |
| P5 | QuickJS worker 沙箱、桥接、直接工具存根 | aligned | S4：真实 worker 端到端 |
| P6 | 外层文本：`ptc_error`、墙钟提示、dropped 字段、`PTC_DELIVERY_INCOMPLETE` | aligned | S5 与 `ToolsTest.RunCode*` |
| P7 | 子调用并发调度（最多 16 路，sequential 独占，队首 sequential 阻塞后续） | partial | S3：`SubcallSchedulerTest`、`RunCodeRunsParallelChildrenAtOnceUpToTheLimit`、`RunCodeRunsSequentialChildrenAlone`。差异：hook、权限、事件仍在宿主线程按顺序执行，只有子工具的 `Execute` 并发 |
| P8 | 取消与 deadline 透传到进行中的子工具 | partial | S3：`RunCodeCancelStopsAnInFlightBashCommand`。bash、ACP、子代理响应取消标志；read/grep/glob 等短工具运行至结束，MCP 工具仍无取消通道 |
| P9 | 批次时钟、admission 暂停、Bash 延长（program-wall-clock 规则） | missing | — |
| P10 | 子结果 `data` 结构化投影（当前恒为空对象） | partial | — |
| P11 | `store` / `load`（Session 级值存储） | missing | — |
| P12 | 脚本导入（`import()`）与 saved scripts | missing | — |
| P13 | retained facts、媒体投影、session store | missing | — |
| P14 | 工具搜索延迟加载：超阈值（>64 个或超 27,500 token / 窗口 15%）的 MCP 工具不进入工具列表；`tool_search`（BM25）返回完整定义；`mcp_invoke` 网关把调用解析到目标，目标重新经过权限与 hook；未直接调用的延迟工具被拒绝 | partial | S6：`ToolSearchTest.*`、`TurnRunnerTest.Gateway*`、`TurnServiceTest.ManyMcp*`（65 个真实 stdio MCP 工具端到端）。差异：PTC 开启时不延迟（上游按 PTC 规则保留完整列表）；无前缀窗口（P15）；无 `namespace`、`select:`、`directCall`、分页与 `mcp__<server>` 列表；检索结果格式为 C++ 自定，目录与提示文案未逐字对齐 |
| P15 | 前缀窗口冻结：窗口内 tools 声明与系统提示词字节稳定；中途变化以追加提示告知，移除的工具返回"本会话暂不可用" | partial | S7：`WindowFreezeTest.*`（6 项，含两轮声明逐字段相同、第二轮提示含新增工具、移除工具报错、指纹变化重置）。差异：偏差提示文案为自定、每轮陈述完整偏差但不写入持久化历史（缓存在有偏差的窗口会分叉一次）；整个系统提示词（含 skills 目录与 AGENTS.md）在窗口内冻结，窗口中途的 skill 与项目指令变化要到下个窗口才生效；无 `<tool-availability-update>` 上游文案与"仅变化时提示" |
| P16 | 分段历史压缩与按需检索：压缩前细节归档，模型可按需取回 | partial | S10：`HistorySearch*`（14 项：归档内容、声明条件、有界检索、Session 隔离、提示条件、不可读归档不泄露路径）。差异：上游由模型用 `read` 读取快照目录（Agent 可读路径授权），这里新增专用工具 `history_search`（子串匹配，非 BM25，多词需同条消息）；归档为每次压缩一个 JSON 文件（`compactions/<id>.json`，非 JSONL，无时间戳）；归档写入失败使 Turn 失败，与上游先写归档后切换 active 的顺序一致；提示位于系统提示而非摘要消息；触发压缩的当轮不声明该工具；segment_profile（Bunny 分段）路径无专门测试 |
| P17 | Bunny 协调器 + 账本 + 隔离工作线（`/space`），拆为 P17a–e。已完成 P17a；P17b 的存储与真实 Session 已完成，生产入口未接 | partial | S12：`WorklineStoreTest.*`（9 项）；S13/S14：`AssignmentStoreTest.*`、`AssignmentSession*`（16 项：派发得到真实的 task Session（父为派发方、标题为任务、可由 SessionStore 读取）、两次派发得到两个可读 Session、report_back 落盘且重启保留、建会话失败不留痕迹、状态机与恢复、写入失败保留旧字节）。仍未满足：派发只有库接口（`AssignmentStore` + `Server::AssignmentSessionFactory`），没有 RPC 或工具入口（`assignment_create`），生产路径不调用；无 worktree（推迟）；派发方只校验非空，无协调者身份校验；转换表不含 review_failed 与 waiting→cancelled；无 SQLite（按行为验收，文件存储）。未做：P17c 事件账本与恢复、P17d 槽位与等待让位、P17e 报告合并；推迟：coordinator 角色治理、TUI `/space`、审阅 verdict、自动 worktree |
| P18 | 强模型统筹 + 轻量模型执行：worker 子代理可指定执行模型，统筹与执行的 Token 占比可观测 | partial | S11：`*Subagent*`、`*Delegat*`、`ConfigTest.ParsesSubagent*`（117 项相关用例）。已有：`subagentModel`（仅 worker）、task 的 `model` 优先、子 Session 元数据记录 modelSource 与 subagentRole、`usage.jsonl` 按角色记录，ACP 快照给出 coordinatorTokens / workerTokens / workerShare。差异：无自动拆解与按 Token 占比调度；无远端规则（上游 agent_subagent_model_rules）；无目标 Agent 模型一级；无效模型在子 Turn 运行时才失败（上游在创建前失败）；session report 不含 usage；"约 10% / 90%"在上游是技术报告的离线统计，不是运行时指标 |
| P19 | `/btw` 旁路提问：不阻塞主任务、不写入主会话、不出现在会话列表 | partial | S8：`AcpServerTest.SideQuestion*`、`SideSession*`（主 prompt 阻塞时 btw 仍返回；父账本不变；`session/list` 不含 peek）。修复：`SessionList` 过滤 peek（原先列出了 BTW 会话）。差异：C++ 无交互式 TUI，`/btw` 界面命令不存在，入口仅为 ACP `mcode/session/btw`；无取消通道与登录检查；`session/load` 仍可按 id 打开旁路会话（上游是否拒绝未核实）；无 `visibility: hidden` 与 `peek_btw_session` purpose 字段 |
| P20 | `/goal` 预算自治：目标工具注册到 Turn；Turn 用量计入目标；目标仍 active 时自动续跑直到完成、阻塞、暂停或预算用尽 | partial | S9：`GoalTurnTest.*`、`GoalToolTest.*`（14 项：工具声明条件、create/get/update、计量、预算停止、续跑两轮、续跑上限 10）。差异：complete 后不再请求最终回复（上游会）；预算耗尽后不开 budget summary 轮（上游会）；续跑上限 10 为每次 Run 总轮数；update_goal 参数为 status/reason（上游为 mode/summary）；无无进展熔断、verifier、5 轮审计、等待态；计量口径为 input+cache+output（上游旧口径不含缓存）；`mcode exec` 未传线程目标开关 |

## P17 子步骤（只读评估结论）

- P17a 工作线目录与 space 记录：最小版本，`context.md` 带 revision，冲突写入被拒，索引原子替换。
- P17b 派发任务与隔离目录：assignment 状态机，每任务独立 Session 与工作目录，worktree 为可选增强。
- P17c 持久化账本：JSONL 事件日志 + 原子索引，启动恢复；不引入 SQLite（C++ 无 SQLite 依赖，按行为验收）。
- P17d 并发槽位与等待让位：用户级上限（默认 20，可配置），FIFO，等待态不占槽。
- P17e 报告合并：worker 结束产生 task-report，协调者 Turn 结束后统一投递。
- 推迟：coordinator 角色治理、TUI `/space`、审阅 verdict 全链路、自动 worktree。

## 执行顺序

剩余工作按依赖排列。每一步完成后，先补测试（golden 或真实运行），再把本表对应行改为 `aligned`，然后运行 `node parity/check.mjs`。

1. **P7 收尾**：把 before/after-tool hook 与权限检查移入子调用的执行线程，使上游的“每个子调用一条流水线”语义完整成立。需要先证明这些 hook 与 `TurnRunner` 的共享状态（上下文消息、事件回调）在并发下安全。
   同时修复残余风险：子调用结果回填到 worker 的 stdin 目前是阻塞写。若 worker 的 stdout 管道已满且宿主正阻塞在 stdin 写入上，两端会互相等待。改为非阻塞写入并与读取一起 poll，再用并发大结果测试覆盖。
2. **P8 收尾**：给 MCP 工具增加取消通道（stdio 客户端在取消时关闭该调用），并让长时间运行的子工具都接收取消标志。
3. **P9**：批次时钟与 admission 暂停，对齐 `program-wall-clock.ts`。依赖 P7 的调度器来计算批次 deadline。
4. **P10**：子结果 `data` 投影。白名单读取 `task_query`、`task_output`、`task_stop` 等的结构化结果。
5. **P11 → P12 → P13**：按依赖顺序实现。每项都需要 Session 存储或脚本加载的接入，应分别提交。

## 更新规则

- 只有有验证的项才能改为 `aligned`。
- 不能通过删除测试或放宽 golden 来让检查通过。
- 上游变更时，重新运行 `parity/gen-structured-return-golden.cjs`，并在 PLAN 中记录上游 commit。
