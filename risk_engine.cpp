#include <array>
#include <cstdint>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

// 对应 INPUT 中的单条规则配置（未配置字段为 std::nullopt）
struct RuleConfig {
    std::optional<std::string> maxOrderNotional;
    std::optional<bool> allowMarket;
    std::optional<bool> allowTrading;
};

// 对应 INPUT 中的单笔订单
struct OrderInput {
    std::string orderId;
    std::string userId;
    std::string symbol;
    std::string type; // "LIMIT" or "MARKET"
    std::optional<std::string> price;
    std::optional<std::string> estimatedPrice;
    std::string quantity;
};

// 对应整个 INPUT
struct RiskCheckInput {
    std::unordered_map<std::string, std::unordered_map<std::string, RuleConfig>> userSymbols;
    std::unordered_map<std::string, RuleConfig> users;
    std::unordered_map<std::string, RuleConfig> symbols;
    RuleConfig global;
    std::vector<OrderInput> orders;
};

// 对应 OUTPUT 中的字段来源包装
template <typename T>
struct RuleField {
    T value;
    std::string source; // "USER_SYMBOL" | "USER" | "SYMBOL" | "GLOBAL" | "DEFAULT"
};

struct EffectiveRules {
    std::optional<RuleField<std::string>> maxOrderNotional; // 全部缺省则为空，不校验
    RuleField<bool> allowMarket{true, "DEFAULT"};
    RuleField<bool> allowTrading{true, "DEFAULT"};
};

struct OrderCheckOutput {
    std::string orderId;
    std::string status;               // "ACCEPTED" or "REJECTED"
    std::vector<std::string> reasons; // 非短路收集全部原因
    EffectiveRules effectiveRules;
};

// ============================================================================
// 核心单函数实现：解析规则 + 计算订单名义价值 + 校验订单
// ============================================================================
std::vector<OrderCheckOutput> evaluateOrders(const RiskCheckInput& input) {
    // 局部辅助 1：用 __int128 解析与比较十进制字符串，避免 double 精度丢失及 int64_t 乘法溢出
    struct Dec {
        __int128 mantissa = 0;
        uint32_t scale = 0;
    };
    constexpr __int128 kMax128 =
        static_cast<__int128>((static_cast<unsigned __int128>(1) << 127) - 1);

    auto parseDec = [&](const std::string& s) -> std::optional<Dec> {
        if (s.empty()) return std::nullopt;
        size_t i = 0;
        bool neg = false;
        if (s[i] == '-') {
            neg = true;
            ++i;
        } else if (s[i] == '+') {
            ++i;
        }
        if (i >= s.size()) return std::nullopt;

        __int128 val = 0;
        uint32_t frac = 0;
        bool dot = false, has_digit = false;
        for (; i < s.size(); ++i) {
            char c = s[i];
            if (c == '.') {
                if (dot) return std::nullopt;
                dot = true;
                continue;
            }
            if (c < '0' || c > '9') return std::nullopt;
            has_digit = true;
            int d = c - '0';
            if (val > (kMax128 - d) / 10) return std::nullopt;
            val = val * 10 + d;
            if (dot) ++frac;
        }
        if (!has_digit) return std::nullopt;
        while (frac > 0 && val % 10 == 0) {
            val /= 10;
            --frac;
        }
        if (val == 0) return Dec{0, 0};
        return Dec{neg ? -val : val, frac};
    };

    // 判断 quantity * price > limit（精确十进制比较；异常/溢出时 Fail-Closed 返回 true）
    auto isNotionalExceeded = [&](const std::string& qtyStr,
                                  const std::string& priceStr,
                                  const std::string& limitStr) -> bool {
        auto q = parseDec(qtyStr), p = parseDec(priceStr), lim = parseDec(limitStr);
        if (!q || !p || !lim) return true;

        auto abs128 = [](__int128 x) -> unsigned __int128 {
            return x < 0 ? static_cast<unsigned __int128>(-(x + 1)) + 1
                         : static_cast<unsigned __int128>(x);
        };
        auto pow10 = [&](uint32_t exp) -> std::optional<unsigned __int128> {
            unsigned __int128 r = 1;
            for (uint32_t i = 0; i < exp; ++i) {
                if (r > static_cast<unsigned __int128>(kMax128) / 10) return std::nullopt;
                r *= 10;
            }
            return r;
        };

        // 1) orderNotional = quantity * effectivePrice
        Dec notional{0, 0};
        if (q->mantissa != 0 && p->mantissa != 0) {
            unsigned __int128 uq = abs128(q->mantissa), up = abs128(p->mantissa);
            if (uq > static_cast<unsigned __int128>(kMax128) / up) return true;
            notional.mantissa = q->mantissa * p->mantissa;
            notional.scale = q->scale + p->scale;
            while (notional.scale > 0 && notional.mantissa % 10 == 0) {
                notional.mantissa /= 10;
                --notional.scale;
            }
        }

        // 2) 比较 notional > lim
        if (notional.mantissa == 0 && lim->mantissa == 0) return false;
        bool n_neg = notional.mantissa < 0, l_neg = lim->mantissa < 0;
        if (n_neg != l_neg) return !n_neg;

        auto dn = pow10(notional.scale), dl = pow10(lim->scale);
        if (!dn || !dl) return true;

        unsigned __int128 un = abs128(notional.mantissa), ul = abs128(lim->mantissa);
        unsigned __int128 int_n = un / *dn, int_l = ul / *dl;
        int cmp = 0;
        if (int_n != int_l) {
            cmp = (int_n > int_l) ? 1 : -1;
        } else {
            unsigned __int128 fn = un % *dn, fl = ul % *dl;
            if (notional.scale < lim->scale) {
                auto s = pow10(lim->scale - notional.scale);
                if (!s) return true;
                fn *= *s;
            } else if (lim->scale < notional.scale) {
                auto s = pow10(notional.scale - lim->scale);
                if (!s) return true;
                fl *= *s;
            }
            if (fn != fl) cmp = (fn > fl) ? 1 : -1;
        }
        return (n_neg ? -cmp : cmp) > 0;
    };

    // 主流程：逐笔解析规则 -> 计算名义价值 -> 校验订单
    std::vector<OrderCheckOutput> results;
    results.reserve(input.orders.size());

    for (const auto& order : input.orders) {
        OrderCheckOutput out;
        out.orderId = order.orderId;

        // 定位 4 个层级的规则指针（不存在则为 nullptr）
        const RuleConfig* us = nullptr;
        if (auto uit = input.userSymbols.find(order.userId); uit != input.userSymbols.end()) {
            if (auto sit = uit->second.find(order.symbol); sit != uit->second.end()) {
                us = &sit->second;
            }
        }
        const RuleConfig* u = nullptr;
        if (auto it = input.users.find(order.userId); it != input.users.end()) {
            u = &it->second;
        }
        const RuleConfig* s = nullptr;
        if (auto it = input.symbols.find(order.symbol); it != input.symbols.end()) {
            s = &it->second;
        }
        const RuleConfig* g = &input.global;

        // --------------------------------------------------------
        // 1. 解析最终规则（三个字段独立按各自优先级查找）
        // --------------------------------------------------------
        // 1.1 maxOrderNotional: USER_SYMBOL -> USER -> SYMBOL -> GLOBAL（缺省不设默认值）
        const std::array<std::pair<const char*, const RuleConfig*>, 4> fullChain{{
            {"USER_SYMBOL", us}, {"USER", u}, {"SYMBOL", s}, {"GLOBAL", g}
        }};
        for (const auto& [src, cfg] : fullChain) {
            if (cfg && cfg->maxOrderNotional.has_value()) {
                out.effectiveRules.maxOrderNotional = RuleField<std::string>{*cfg->maxOrderNotional, src};
                break;
            }
        }

        // 1.2 allowMarket: USER_SYMBOL -> USER -> SYMBOL -> GLOBAL（缺省 true / DEFAULT）
        for (const auto& [src, cfg] : fullChain) {
            if (cfg && cfg->allowMarket.has_value()) {
                out.effectiveRules.allowMarket = RuleField<bool>{*cfg->allowMarket, src};
                break;
            }
        }

        // 1.3 allowTrading: USER_SYMBOL -> USER -> SYMBOL（不查 GLOBAL；缺省 true / DEFAULT）
        const std::array<std::pair<const char*, const RuleConfig*>, 3> tradingChain{{
            {"USER_SYMBOL", us}, {"USER", u}, {"SYMBOL", s}
        }};
        for (const auto& [src, cfg] : tradingChain) {
            if (cfg && cfg->allowTrading.has_value()) {
                out.effectiveRules.allowTrading = RuleField<bool>{*cfg->allowTrading, src};
                break;
            }
        }

        // --------------------------------------------------------
        // 2. 计算订单有效价格 & 3. 校验订单（全量收集 reasons）
        // --------------------------------------------------------
        // 3.1 校验 allowTrading
        if (!out.effectiveRules.allowTrading.value) {
            out.reasons.emplace_back("TRADING_DISABLED");
        }

        // 3.2 校验 MARKET 单的 allowMarket
        if (order.type == "MARKET" && !out.effectiveRules.allowMarket.value) {
            out.reasons.emplace_back("MARKET_ORDER_DISABLED");
        }

        // 3.3 计算名义价值并校验 maxOrderNotional（仅在规则存在时校验）
        if (out.effectiveRules.maxOrderNotional.has_value()) {
            const std::optional<std::string>& effectivePrice =
                (order.type == "LIMIT") ? order.price : order.estimatedPrice;

            if (!effectivePrice.has_value()) {
                out.reasons.emplace_back("MISSING_EFFECTIVE_PRICE");
            } else if (isNotionalExceeded(order.quantity,
                                          *effectivePrice,
                                          out.effectiveRules.maxOrderNotional->value)) {
                out.reasons.emplace_back("MAX_ORDER_NOTIONAL_EXCEEDED");
            }
        }

        out.status = out.reasons.empty() ? "ACCEPTED" : "REJECTED";
        results.push_back(std::move(out));
    }

    return results;
}

// ============================================================================
// 样例验证与输出打印
// ============================================================================
// static std::string toJson(const std::vector<OrderCheckOutput>& results) {
//     std::string out = "{\"orders\":[";
//     for (size_t i = 0; i < results.size(); ++i) {
//         if (i > 0) out += ",";
//         const auto& r = results[i];
//         out += "{\"orderId\":\"" + r.orderId + "\",";
//         out += "\"status\":\"" + r.status + "\",";
//         out += "\"reasons\":[";
//         for (size_t j = 0; j < r.reasons.size(); ++j) {
//             if (j > 0) out += ",";
//             out += "\"" + r.reasons[j] + "\"";
//         }
//         out += "],\"effectiveRules\":{";
//         if (r.effectiveRules.maxOrderNotional.has_value()) {
//             out += "\"maxOrderNotional\":{\"value\":\"" +
//                    r.effectiveRules.maxOrderNotional->value + "\",\"source\":\"" +
//                    r.effectiveRules.maxOrderNotional->source + "\"},";
//         }
//         out += "\"allowMarket\":{\"value\":" +
//                std::string(r.effectiveRules.allowMarket.value ? "true" : "false") +
//                ",\"source\":\"" + r.effectiveRules.allowMarket.source + "\"},";
//         out += "\"allowTrading\":{\"value\":" +
//                std::string(r.effectiveRules.allowTrading.value ? "true" : "false") +
//                ",\"source\":\"" + r.effectiveRules.allowTrading.source + "\"}";
//         out += "}}";
//     }
//     out += "]}";
//     return out;
// }
//
// static void expect(bool cond, const char* msg) {
//     if (!cond) throw std::runtime_error(std::string("Test failed: ") + msg);
// }
//
// int main() {
//     RiskCheckInput input;
//     input.userSymbols["vip1"]["BTCUSDT"] = RuleConfig{"50000", false, false};
//     input.users["vip1"] = RuleConfig{std::nullopt, std::nullopt, true};
//     input.users["blocked1"] = RuleConfig{std::nullopt, std::nullopt, false};
//     input.symbols["BTCUSDT"] = RuleConfig{std::nullopt, std::nullopt, false};
//     input.global = RuleConfig{"100000", std::nullopt, std::nullopt};
//     input.orders = {
//         {"o1", "vip1", "BTCUSDT", "MARKET", std::nullopt, "30000", "2"},
//         {"o2", "blocked1", "ETHUSDT", "LIMIT", "1", std::nullopt, "1"},
//         {"o3", "normal1", "BTCUSDT", "LIMIT", "1", std::nullopt, "1"},
//         {"o4", "normal1", "SOLUSDT", "MARKET", std::nullopt, "1", "1"},
//     };
//
//     auto results = evaluateOrders(input);
//     const std::string outputJson = toJson(results);
//
//     const std::string expectedJson =
//         R"({"orders":[)"
//         R"({"orderId":"o1","status":"REJECTED","reasons":["TRADING_DISABLED","MARKET_ORDER_DISABLED","MAX_ORDER_NOTIONAL_EXCEEDED"],"effectiveRules":{"maxOrderNotional":{"value":"50000","source":"USER_SYMBOL"},"allowMarket":{"value":false,"source":"USER_SYMBOL"},"allowTrading":{"value":false,"source":"USER_SYMBOL"}}},)"
//         R"({"orderId":"o2","status":"REJECTED","reasons":["TRADING_DISABLED"],"effectiveRules":{"maxOrderNotional":{"value":"100000","source":"GLOBAL"},"allowMarket":{"value":true,"source":"DEFAULT"},"allowTrading":{"value":false,"source":"USER"}}},)"
//         R"({"orderId":"o3","status":"REJECTED","reasons":["TRADING_DISABLED"],"effectiveRules":{"maxOrderNotional":{"value":"100000","source":"GLOBAL"},"allowMarket":{"value":true,"source":"DEFAULT"},"allowTrading":{"value":false,"source":"SYMBOL"}}},)"
//         R"({"orderId":"o4","status":"ACCEPTED","reasons":[],"effectiveRules":{"maxOrderNotional":{"value":"100000","source":"GLOBAL"},"allowMarket":{"value":true,"source":"DEFAULT"},"allowTrading":{"value":true,"source":"DEFAULT"}}})"
//         R"(]})";
//
//     expect(outputJson == expectedJson, "sample output mismatch");
//
//     // 边界自检：allowTrading 不查 GLOBAL、maxOrderNotional 缺省跳过校验、小数精度与溢出 Fail-Closed
//     {
//         RiskCheckInput edge;
//         edge.global = RuleConfig{std::nullopt, true, false};
//         edge.orders = {{"t1", "u1", "BTCUSDT", "LIMIT", "999999999", std::nullopt, "999999999"}};
//         auto r = evaluateOrders(edge);
//         expect(r[0].status == "ACCEPTED" && !r[0].effectiveRules.maxOrderNotional.has_value() &&
//                    r[0].effectiveRules.allowTrading.value &&
//                    r[0].effectiveRules.allowTrading.source == "DEFAULT",
//                "allowTrading ignores GLOBAL & omitted maxOrderNotional skips check");
//     }
//     {
//         RiskCheckInput dec;
//         dec.global = RuleConfig{"50200", std::nullopt, std::nullopt};
//         dec.orders = {
//             {"eq", "u", "BTCUSDT", "LIMIT", "125.50", std::nullopt, "400"},
//             {"over", "u", "BTCUSDT", "LIMIT", "125.50", std::nullopt, "400.0001"},
//             {"huge", "u", "BTCUSDT", "MARKET", std::nullopt, "999999999999999999999999", "999999999999999999999999"},
//         };
//         auto r = evaluateOrders(dec);
//         expect(r[0].status == "ACCEPTED", "exact equality should be ACCEPTED");
//         expect(r[1].status == "REJECTED" && r[1].reasons.size() == 1 &&
//                    r[1].reasons[0] == "MAX_ORDER_NOTIONAL_EXCEEDED",
//                "fractional exceed should be REJECTED");
//         expect(r[2].status == "REJECTED" && r[2].reasons.size() == 1 &&
//                    r[2].reasons[0] == "MAX_ORDER_NOTIONAL_EXCEEDED",
//                "overflow should fail-closed");
//     }
//
//     std::cout << outputJson << "\n";
//     return 0;
// }
