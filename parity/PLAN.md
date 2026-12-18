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
| P7 | 子调用并发调度（最多 16 路，sequential 独占，队首 sequential 阻塞后续） | partial | S3：`SubcallSchedulerTest`、并发/sequential 测试；S23：`RunCodeLargeChildResult*`（回填非阻塞，1 MiB 结果在 worker 持续写 stdout 时送达）、`TurnRunnerTest.ParallelNestedChildren*`（4 个子调用真实重叠，准入顺序与 tool_call_id 唯一，hook 调用 4 次）。差异（有意不做）：hook、权限与事件仍在宿主主线程按调用顺序执行，只有子工具的 execute 并发。理由：TurnRunner 的上下文消息、扩展状态与 hook 状态是非线程安全的共享状态，移入线程需逐一加锁并证明，风险大于收益；上游是完整流水线并发，这是与上游的主要语义差异。 |
| P8 | 取消与 deadline 透传到进行中的子工具 | partial | S3：bash 取消（`RunCodeCancelStopsAnInFlightBashCommand`）；S21：MCP stdio 取消（`McpCancel*`，6 项：约 300 ms 返回 CANCELLED、发送 notifications/cancelled、晚到响应被丢弃、Turn 级取消）。仍未覆盖：read/grep/glob 等短工具运行至结束；ACP 与子代理的取消路径未经本轮专门验证；deadline 不打断正在运行的子工具；MCP 的 `Send` 仍为阻塞写（服务器长期不读 stdin 时取消可能卡在写入上）；无 HTTP 传输。 |
| P9 | 批次时钟、admission 暂停、Bash 延长（program-wall-clock 规则） | partial | S22：`PtcBatchClock*`（17 项，含真实 worker 跟随延长）。已有：同一模型回复内的 run_code 共享批次时钟（取大不重计）；过期批次拒绝且不启动 worker；准入（authorize/hook）期间暂停；前景 bash 超时延长（上限 3600000 ms，+5000 ms 余量）；运行中的程序跟随延长（worker 协议新增 wall_clock 消息）。差异：过期批次不复活（上游先 raise 后判断）；后台 bash（run_in_background）不延长；无 timeout_ms 的 bash 不受程序截止约束（上游 ptcDeadline）；Turn 级 timeout_ms 仍为硬上限；worker 协议新增消息是进程模型所需。 |
| P10 | 子结果 `data` 结构化投影 | partial | S20：`PtcDataProjection*`（13 项）。bash 给出 exitCode/timedOut/truncated；task_query/task_output/task_stop 给出 status 与 taskId；read 仅 path；其它工具为 {}；data 超 16 KiB 省略并标记 dataOmitted。差异：C++ 的 task 工具返回文本而非 JSON，status 由文本解析，格式变化时静默退回 {}；read 无 lines（工具未提供行数）；上游 bash 另有 status（background）与其它字段，C++ 无后台状态；超限阈值为本地规定；信号终止的 bash exitCode 为 -1。 |
| P11 | `store` / `load`（Session 级值存储） | partial | S24：`PtcStore*`、`PtcStoreHost.*`（存储类、路径安全、跨 Session 隔离、限额、key/undefined 拒绝、停止丢弃）与 `PtcStoreRunCode.*`（真实 worker 端到端：跨 run 读取、跨 Session 不可见、超限被捕获并计数）。实现：每 Session 目录 `ptc-store/`，每 key 一个值文件（SHA-256 文件名）+ 原子替换的 index.json；load 用 SharedArrayBuffer + Atomics.wait 惰性经宿主读取。差异：限额（单值 1 MiB、200 键、16 MiB）为规格新增，上游无对应常量；持久化（上游为临时目录）；无 beta.ptcStore 开关（PTC 开启即绑定）；计数未输出到 run_code 结果或日志；无删除；Turn 级接线（turn_service）无专门测试；会话删除是否清理 ptc-store/ 未验证；仅在 Node 16 上做了 E2E。 |
| P12 | 脚本导入（`import()`）与 saved scripts | partial | S25：`PtcScript*`（18 项，含路径逃逸、符号链接、大小上限、覆盖拒绝、直接工具存根；E2E：导入允许根内的 helper、相对导入、导入失败可 catch、运行保存的脚本、导入计入计算预算）。差异：允许根由 `ptcScripts` 配置，规格新增；无 list/delete 工具（推迟）；导入记录的落点与上游 details 结构不同；仅在 Node 16 上做了 E2E；`beta.ptcScripts` 独立开关无。 |
| P13 | retained facts、媒体投影、session store 接入 | partial | S26：`PtcRetained*`（6 项：truncation 带 call id、bash_exit、child_error 截断至 200 字符、delivery_incomplete、媒体挂在 ToolResult 与 ToolResultMessage 上）。差异与未完成：（1）当前构建没有任何路径产生图片：`read` 无图片分支，MCP 把图片渲染为 "[image content omitted]"，测试用的是夹具；（2）media 不送达模型：Anthropic 与 OpenAI 序列化均不包含 media，模型看不到图片；（3）details 不进入 ToolResultMessage，transcript 与事件看不到；（4）会话持久化丢弃 media；（5）只实现了 truncation（仅 truncated:true）、bash_exit、child_error、delivery_incomplete 四类，上游另有 background_task、media_delivery、approval、outcome_unknown、budget_exceeded；（6）无媒体预算（上游 selectMultimodalAttachments）；（7）媒体取自 hook 之前的原始结果；（8）失败在 worker 启动前发生时无 details。 |
| P14 | 工具搜索延迟加载：超阈值（>64 个或超 27,500 token / 窗口 15%）的 MCP 工具不进入工具列表；`tool_search`（BM25）返回完整定义；`mcp_invoke` 网关把调用解析到目标，目标重新经过权限与 hook；未直接调用的延迟工具被拒绝 | partial | S6：`ToolSearchTest.*`、`TurnRunnerTest.Gateway*`、`TurnServiceTest.ManyMcp*`（65 个真实 stdio MCP 工具端到端）。差异：PTC 开启时不延迟（上游按 PTC 规则保留完整列表）；无前缀窗口（P15）；无 `namespace`、`select:`、`directCall`、分页与 `mcp__<server>` 列表；检索结果格式为 C++ 自定，目录与提示文案未逐字对齐 |
| P15 | 前缀窗口冻结：窗口内 tools 声明与系统提示词字节稳定；中途变化以追加提示告知，移除的工具返回"本会话暂不可用" | partial | S7：`WindowFreezeTest.*`（6 项，含两轮声明逐字段相同、第二轮提示含新增工具、移除工具报错、指纹变化重置）。差异：偏差提示文案为自定、每轮陈述完整偏差但不写入持久化历史（缓存在有偏差的窗口会分叉一次）；整个系统提示词（含 skills 目录与 AGENTS.md）在窗口内冻结，窗口中途的 skill 与项目指令变化要到下个窗口才生效；无 `<tool-availability-update>` 上游文案与"仅变化时提示" |
| P16 | 分段历史压缩与按需检索：压缩前细节归档，模型可按需取回 | partial | S10：`HistorySearch*`（14 项：归档内容、声明条件、有界检索、Session 隔离、提示条件、不可读归档不泄露路径）。差异：上游由模型用 `read` 读取快照目录（Agent 可读路径授权），这里新增专用工具 `history_search`（子串匹配，非 BM25，多词需同条消息）；归档为每次压缩一个 JSON 文件（`compactions/<id>.json`，非 JSONL，无时间戳）；归档写入失败使 Turn 失败，与上游先写归档后切换 active 的顺序一致；提示位于系统提示而非摘要消息；触发压缩的当轮不声明该工具；segment_profile（Bunny 分段）路径无专门测试 |
| P17 | Bunny 协调器 + 账本 + 隔离工作线（`/space`），拆为 P17a–e。已完成 P17a、P17b（库接口、RPC 入口、真实 Session）、P17c（事件账本）、P17d（`AssignmentQueue` 已接入生产 RPC，S17）；P17e 库层与生产接线（`AssignmentReportService` 经 `Server` 注入，S18/S27）；P17 执行驱动已接入（派发即后台运行子 Turn，终态回写，报告只追加到协调者账本，S27）；可靠性：终态回写与报告投递有界重试（1 次首次尝试 + 5 次重试，间隔 50–800 ms，与规格间隔数一致），最终失败写 warning 并保持 running；启动时遗留的 running 任务标记 failed（"interrupted by restart"）（S28）。剩余缺口：仅模拟遗留（未做真实进程崩溃测试）；遗留任务不通知 assigner；报告在 DeliverFn 被拒时不在有界重试内；无 waiting_* 释放槽位路径；已有模型工具 assignment_create（只在普通会话声明，任务子会话不声明以防递归，与 RPC 共用派发路径，S29）；未做 assignment_send/summary/stop | partial | S12：工作线存储（9 项）；S13/S14：派发与真实 Session；S15：`mcode/assignment/dispatch` RPC（8 项）；S16：`AssignmentLedger*`（9 项：事件顺序与 seq、从事件重建 record、按 event_id 去重、seq 断裂标记损坏、失败写入回滚）。P17c 差异：事件去重在重放时做（上游为唯一索引），`dispatched` 事件携带完整快照（否则 record 丢失后无法重建），撕裂的末行不自动修复（需决策）；record.json 替换未 fsync（账本承担持久性）。P17d：生产 RPC 已经经过槽位队列（`assignmentConcurrency`，默认 20，非正整数报错）；RPC 尚不暴露队列 warnings；未做：P17 执行驱动（派发后尚无任何东西运行子会话的 Turn，因此完成事件与报告在生产中不会触发；需接入 DelegationRuntime 并在完成时调用 Transition 与 OnAssignmentFinished，并在协调者 Turn 生命周期调用 SetCoordinatorBusy）；推迟：coordinator 角色治理、TUI `/space`、审阅 verdict、自动 worktree；无模型可调用的 assignment 工具 |
| P18 | 强模型统筹 + 轻量模型执行：协调者经 assignment_create 拆解派发，执行层 Turn 使用 subagentModel；Token 占比只观测 | partial | S30：`AssignmentModel*`（5 项：执行层用 subagentModel、协调者保留父模型、未配置时沿用父模型、子会话元数据先于 Turn 写入记录模型与来源、两个任务都完成并回报）；S11：占比汇总。修复：assignment 子 Turn 原先角色为 other，subagentModel 不生效，现设为 worker（server.cc:2149/2192）。差异：上游的执行模型由用户的任务模型规则（远端）决定并在派发前校验，这里是本地全局 subagentModel，无派发前校验，未知模型按默认回退；模型来源词汇为 parent（沿用既有），规格写的 inherited 未采用；上游按 assigner 配置，这里全局一份；无自动拆解的确定性代码（拆解由协调者模型完成，与上游一致）；Token 占比不作调度依据（与上游一致）。 |
| P19 | `/btw` 旁路提问：不阻塞主任务、不写入主会话、不出现在会话列表 | partial | S8：语义部分已验收（ACP `mcode/session/btw`：主 prompt 阻塞时仍返回；父账本不变；会话列表不含旁路会话）。界面部分不可行（推迟）：本仓库没有交互式终端输入循环（无 readline、无 raw mode、无交互读取，`src/tui` 仅有 cli 与 headless），`/btw` 斜杠命令没有宿主。在本仓库实现 TUI 等于新建一个终端应用，不属于对齐范围，需单独立项。 |
| P20 | `/goal` 预算自治：目标工具注册；计量；续跑；complete 后最终回复轮；budget_limited 后 summary 轮 | partial | S19：`GoalTurnTest.*`、`GoalToolTest.*`（complete 后一轮最终回复、预算耗尽后一轮 summary、收尾轮拒绝工具调用、续跑上限）。差异：最终回复与 summary 为工作轮后的独立隐藏轮（上游为同轮内或 hook 驱动）；最终回复的空回复重试未实现；summary 文案取上游 budget-limit.md 全文，省略 "Time spent" 行（无 active-time 计数）；收尾拒绝经 authorize 实现，不是上游 hook；续跑规则仍为压缩版；未覆盖收尾轮失败与空回复分支。 |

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
