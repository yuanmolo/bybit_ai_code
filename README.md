# Pre-Trade Order Risk Rule Engine (C++)

一个面向交易系统下单前风控校验（Pre-Trade Risk Check）的 C++ 规则引擎实现，核心为单函数 `evaluateOrders`，覆盖**多层级规则优先级解析、高精度定点数名义价值计算、非短路全量风控校验**及标准样例自检测试。

---

## 1. 规则解析与校验逻辑

### 1.1 规则优先级与缺省策略

每个规则字段独立按优先级从高到低查找第一个已配置值：

| 字段 | 查找优先级（高 → 低） | 全部缺省时行为 |
| :--- | :--- | :--- |
| `maxOrderNotional` | `USER_SYMBOL` → `USER` → `SYMBOL` → `GLOBAL` | **不设默认值**；缺省时跳过名义价值上限校验 |
| `allowMarket` | `USER_SYMBOL` → `USER` → `SYMBOL` → `GLOBAL` | 默认 `true`，来源标记为 `DEFAULT` |
| `allowTrading` | `USER_SYMBOL` → `USER` → `SYMBOL`（不查 `GLOBAL`） | 默认 `true`，来源标记为 `DEFAULT` |

### 1.2 订单名义价值计算

- **限价单 (`LIMIT`)**：`effectivePrice = price`
- **市价单 (`MARKET`)**：`effectivePrice = estimatedPrice`
- **名义价值**：$\text{orderNotional} = \text{quantity} \times \text{effectivePrice}$

### 1.3 校验规则与拒绝原因（非短路全量收集）

每笔订单按顺序执行以下全部校验，收集所有触发的拒绝原因：

| 生效规则违反条件 | 返回原因 (`reasons`) |
| :--- | :--- |
| 生效的 `allowTrading == false` | `TRADING_DISABLED` |
| 订单为 `MARKET` 且生效的 `allowMarket == false` | `MARKET_ORDER_DISABLED` |
| `maxOrderNotional` 已配置且 `orderNotional > maxOrderNotional` | `MAX_ORDER_NOTIONAL_EXCEEDED` |

- `reasons` 为空时 `status = "ACCEPTED"`，否则 `status = "REJECTED"`。

---

## 2. 核心工程与风控设计要点

1. **大额存储与全链路防溢出方案（拒绝 `double` 误差与 C++ UB）**
   - **大额金融数据存储**：
     - **接口与规则层原值保存**：`RuleConfig`、`OrderInput`、`EffectiveRules` 中的金额/价格/数量统一使用 `std::string` 存储，规则透传不截断、不失真。
     - **计算层 `__int128` 定点数**：在计算阶段将十进制字符串解析为 `Dec { __int128 mantissa; uint32_t scale; }`（`kMax128` $= 2^{127}-1 \approx 1.7 \times 10^{38}$，可精确表示最多 **38 位十进制数字**，远超 `int64_t` 的 18~19 位与 `double` 的 53 bit 尾数）。
     - **末尾零压缩**：在 `parseDec` 与乘法完成后剔除小数部分末尾多余的 `0`，压低 `scale`，避免无效位数挤占尾数空间。
   - **四道防溢出与防未定义行为（UB）机制**：
     - **解析防溢出**：每累加一位数字 `d` 前先判断 `val > (kMax128 - d) / 10`，超限即返回 `std::nullopt`，杜绝有符号溢出 UB。
     - **乘法防溢出**：通过 `abs128`（以 `-(x + 1) + 1` 转 `unsigned __int128` 规避最小负值取反溢出）取得绝对值后，先校验 `uq > kMax128 / up` 再执行乘法。
     - **比较拆整除零防通分乘爆**：比较 `notional > limit` 时不直接整体乘以 $10^{\Delta\text{scale}}$，而是先比较整数部分 `un / *dn` 与 `ul / *dl`；仅在整数部分相等时，才对纯小数余数 `un % *dn` / `ul % *dl` 做带溢出检查的 `pow10` 对齐缩放。
     - **Fail-Closed 保守拦截**：无论是格式非法、缺失有效价格还是算术/缩放溢出，`isNotionalExceeded` 统一返回 `true` 并触发 `MAX_ORDER_NOTIONAL_EXCEEDED` 拒单。
   - **超大精度扩展性**：若后续需支持超过 38 位的任意长度数值，只需将 `Dec::mantissa` 替换为基于 `std::vector<uint32_t>`（如 $10^9$ 进制）的大整数，上层风控契约无需改动。
2. **单函数紧凑架构与职责清晰**
   - 核心入口为单函数 `evaluateOrders(const RiskCheckInput&)`，内部完成：4 层规则指针定位 → 独立优先级解析 → 名义价值精确计算 → 非短路全量校验。
   - 输入/输出结构体（`RiskCheckInput`、`OrderCheckOutput`、`EffectiveRules`）与 JSON 协议字段一一对应，易于嵌入上游网关或微服务。
3. **规则链差异化抽象**
   - 通过 `fullChain`（含 `GLOBAL`）与 `tradingChain`（不含 `GLOBAL`）严格区分 `allowTrading` 与其余字段的查找范围，确保缺省与回退语义准确。
4. **生产环境演进方向（Notes）**
   - **动态规则热更新**：可将规则快照封装为不可变对象，通过 `std::atomic<std::shared_ptr<const RuleSnapshot>>`（RCU 读多写少无锁切换）实现热更新。
   - **查找零分配优化**：高频场景下可将 `userSymbols` 改为扁平复合 Key 配合透明哈希（C++20 heterogeneous lookup + `std::string_view`），并在规则加载阶段预解析 `Decimal`，消除运行期临时构造与重复解析开销。

---

## 3. AI-Assisted Coding 提示词与协作流程

本项目并非让 AI “一句话生成全部代码”，而是按照 **“工程基线约束 → 拆解契约 → 单函数收敛 → 人工 Code Review 与防溢出审计”** 的人机协同流程逐步推进：

### Step 1：先定风控与 C++ 工程基线（Pre-Flight Constraints）

在输入具体业务题目前，先向 AI 明确技术栈与核心红线，防止生成带浮点误差或未定义行为的代码：

> **Prompt 要点**：
> - 指定使用 **C++** 实现风控核心模块；
> - 严禁使用 `double` 计算金额、价格、名义价值与阈值比较，要求采用**定点数 + `__int128`** 防止精度丢失和中间乘法溢出；
> - 明确异常/溢出时遵循 **Fail-Closed（保守拦截）** 原则，核心路径尽量减少不必要的异常抛出与堆分配；
> - 先对齐不变量与数据结构，再实现逻辑并补充边界自检。

### Step 2：结构化输入规则与 I/O 契约（Requirements & Schema Breakdown）

将需求拆解为 3 个清晰阶段连同标准 `INPUT` / `OUTPUT` 样例喂给 AI，避免 AI 遗漏优先级与缺省边界：

> **Prompt 要点**：
> 1. **规则解析**：给出三个字段各自独立的查找优先级（特别标注 `allowTrading` 不查 `GLOBAL`，`maxOrderNotional` 全部缺省时不设默认值且跳过校验）；
> 2. **名义价值计算**：明确限价单取 `price`、市价单取 `estimatedPrice`，`orderNotional = quantity * effectivePrice`；
> 3. **全量校验**：明确违规条件与 `reasons` 枚举映射，要求**非短路**收集所有原因；
> 4. **绑定样例**：附上 `INPUT` 与期望 `OUTPUT`，要求实现与数据结构字段 1:1 对齐。

### Step 3：向高内聚单函数收敛（Implementation Refinement）

在验证完完整结构与编解码链路后，进一步约束 AI 去掉外围样板代码，收敛为可直接嵌入网关的核心函数：

> **Prompt 要点**：
> - 基于上述规则解析、名义价值计算与校验逻辑，收敛为一个核心函数 `evaluateOrders(const RiskCheckInput&)`；
> - 保留清晰的结构体契约（`RuleConfig`、`OrderInput`、`RiskCheckInput`、`OrderCheckOutput`），减少冗余封装。

### Step 4：人工 Code Review 与极限边界审计（Human-in-the-Loop）

对 AI 生成代码执行关键风险点审查与追问验证：

- **审计大额存储与溢出路径**：确认字符串解析 `parseDec`、乘法 `uq > kMax128 / up`、`abs128` 最小负值取反、以及 `compare` 拆分整数/小数避免通分乘爆均无 UB；
- **边界用例核验**：覆盖 `allowTrading` 忽略 `GLOBAL`、`maxOrderNotional` 缺省跳过校验、小数临界相等（`==` 放行 / 微小超出拒绝）以及超长数字溢出拦截；
- **产出清理**：验证逻辑无误后，将 `main()` 测试与打印脚手架注释保留，仅暴露核心风控函数供上游集成，并将完整设计沉淀至文档。

---

## 4. 输入输出示例

### Input

```json
{
  "userSymbols": {
    "vip1": {
      "BTCUSDT": { "maxOrderNotional": "50000", "allowMarket": false, "allowTrading": false }
    }
  },
  "users": {
    "vip1": { "allowTrading": true },
    "blocked1": { "allowTrading": false }
  },
  "symbols": {
    "BTCUSDT": { "allowTrading": false }
  },
  "global": {
    "maxOrderNotional": "100000"
  },
  "orders": [
    { "orderId": "o1", "userId": "vip1", "symbol": "BTCUSDT", "type": "MARKET", "estimatedPrice": "30000", "quantity": "2" },
    { "orderId": "o2", "userId": "blocked1", "symbol": "ETHUSDT", "type": "LIMIT", "price": "1", "quantity": "1" },
    { "orderId": "o3", "userId": "normal1", "symbol": "BTCUSDT", "type": "LIMIT", "price": "1", "quantity": "1" },
    { "orderId": "o4", "userId": "normal1", "symbol": "SOLUSDT", "type": "MARKET", "estimatedPrice": "1", "quantity": "1" }
  ]
}
```

### Output

```json
{
  "orders": [
    {
      "orderId": "o1",
      "status": "REJECTED",
      "reasons": ["TRADING_DISABLED", "MARKET_ORDER_DISABLED", "MAX_ORDER_NOTIONAL_EXCEEDED"],
      "effectiveRules": {
        "maxOrderNotional": { "value": "50000", "source": "USER_SYMBOL" },
        "allowMarket": { "value": false, "source": "USER_SYMBOL" },
        "allowTrading": { "value": false, "source": "USER_SYMBOL" }
      }
    },
    {
      "orderId": "o2",
      "status": "REJECTED",
      "reasons": ["TRADING_DISABLED"],
      "effectiveRules": {
        "maxOrderNotional": { "value": "100000", "source": "GLOBAL" },
        "allowMarket": { "value": true, "source": "DEFAULT" },
        "allowTrading": { "value": false, "source": "USER" }
      }
    },
    {
      "orderId": "o3",
      "status": "REJECTED",
      "reasons": ["TRADING_DISABLED"],
      "effectiveRules": {
        "maxOrderNotional": { "value": "100000", "source": "GLOBAL" },
        "allowMarket": { "value": true, "source": "DEFAULT" },
        "allowTrading": { "value": false, "source": "SYMBOL" }
      }
    },
    {
      "orderId": "o4",
      "status": "ACCEPTED",
      "reasons": [],
      "effectiveRules": {
        "maxOrderNotional": { "value": "100000", "source": "GLOBAL" },
        "allowMarket": { "value": true, "source": "DEFAULT" },
        "allowTrading": { "value": true, "source": "DEFAULT" }
      }
    }
  ]
}
```

---

## 5. 编译与运行

`risk_engine.cpp` 零第三方依赖，核心逻辑封装在 `evaluateOrders` 函数中；文件末尾注释区保留了标准样例与边界自检用例，如需在 64 位 Linux / macOS / WSL2 / MinGW 环境独立运行验证，取消末尾 `toJson` / `expect` / `main` 的注释后执行：

```bash
g++ -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined risk_engine.cpp -o risk_engine
./risk_engine
```

> **说明**：代码中使用了 GCC/Clang 扩展类型 `__int128`，请在 64 位 GCC 或 Clang（含 WSL2 / MinGW64）下编译运行。
