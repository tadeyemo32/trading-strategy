#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

using json = nlohmann::json;

// ─────────────────────────────────────────────────────────────────────────────
// LOCK FILE  (prevents two instances running at the same time)
// ─────────────────────────────────────────────────────────────────────────────

struct LockFile {
    explicit LockFile(const std::string& path) : path_(path) {
        std::ifstream existing(path_);
        if (existing.good()) {
            throw std::runtime_error(
                "Lock file exists: " + path_ +
                " — another instance may be running. Delete it to force-start.");
        }
        std::ofstream f(path_);
        if (!f) throw std::runtime_error("Cannot create lock file: " + path_);
        f << ::getpid() << '\n';
    }
    ~LockFile() { std::remove(path_.c_str()); }
    LockFile(const LockFile&)            = delete;
    LockFile& operator=(const LockFile&) = delete;
private:
    std::string path_;
};

namespace {

// ─────────────────────────────────────────────────────────────────────────────
// CONFIG & CONSTANTS
// ─────────────────────────────────────────────────────────────────────────────

constexpr const char* kDefaultBackend =
    "https://studious-space-dollop-v67qw5jw5gxq3wx4p-8000.app.github.dev";
constexpr const char* kDefaultApiKey = "Tolu Adeyemo";
constexpr long kRequestTimeoutSeconds = 15L;

const std::vector<std::string> kDefaultWatchlist = {
    "SPY", "QQQ", "AAPL", "NVDA", "GLD"
};

std::string ReadEnvOrDefault(const char* name, const char* fallback) {
    if (const char* value = std::getenv(name)) {
        if (*value != '\0') {
            return value;
        }
    }
    return fallback;
}

struct AppConfig {
    std::string backend = ReadEnvOrDefault("TRADING_BACKEND", kDefaultBackend);
    std::string api_key = ReadEnvOrDefault("TRADING_API_KEY", kDefaultApiKey);
    std::vector<std::string> watchlist = kDefaultWatchlist;
    bool run_strategy = true;
    bool live_trading = false;
    int iterations = 20;
    int poll_seconds = 5;
    int fast_period = 8;
    int slow_period = 21;
    double stop_pct = 0.01;
    double trend_buffer_pct = 0.001;
    double trade_notional = 1000000.0;
};

AppConfig ParseArgs(int argc, char** argv) {
    AppConfig config;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];

        if (arg == "--live") {
            config.run_strategy = true;
            config.live_trading = true;
            continue;
        }
        if (arg == "--iterations") {
            if (i + 1 >= argc) throw std::runtime_error("--iterations needs a value.");
            config.iterations = std::stoi(argv[++i]); continue;
        }
        if (arg == "--fast") {
            if (i + 1 >= argc) throw std::runtime_error("--fast needs a value.");
            config.fast_period = std::stoi(argv[++i]); continue;
        }
        if (arg == "--slow") {
            if (i + 1 >= argc) throw std::runtime_error("--slow needs a value.");
            config.slow_period = std::stoi(argv[++i]); continue;
        }
    }

    config.run_strategy = true;  // Always run strategy by default
    return config;
}

void ValidateConfig(const AppConfig& config) {
    if (config.fast_period <= 0 || config.slow_period <= 0)
        throw std::runtime_error("EMA periods must be positive.");
    if (config.fast_period >= config.slow_period)
        throw std::runtime_error("Fast EMA period must be smaller than slow EMA period.");
    if (config.iterations < 0)
        throw std::runtime_error("Iterations cannot be negative.");
}

void PrintUsage() {
    std::cout
        << "Trend Following Strategy\n\n"
        << "Usage:\n"
        << "  ./trading_sanity_check [--live] [--iterations N] [--fast N] [--slow N]\n\n"
        << "Flags:\n"
        << "  --live         Enable live trading (paper mode by default)\n"
        << "  --iterations N Run for N cycles (0 = infinite, default 20)\n"
        << "  --fast N       Fast EMA period (default 8)\n"
        << "  --slow N       Slow EMA period (default 21)\n\n"
        << "Examples:\n"
        << "  ./trading_sanity_check\n"
        << "  ./trading_sanity_check --iterations 12\n"
        << "  ./trading_sanity_check --live --iterations 0\n"
        << "  ./trading_sanity_check --fast 5 --slow 20\n";
}

// ─────────────────────────────────────────────────────────────────────────────
// SHARED UTILITIES
// ─────────────────────────────────────────────────────────────────────────────

std::string Shorten(std::string text, std::size_t max_size = 240) {
    for (char& ch : text) {
        if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
    }
    if (text.size() <= max_size) return text;
    return text.substr(0, max_size) + "...";
}

double ReadNumber(const json& payload, const char* key) {
    if (!payload.contains(key) || !payload.at(key).is_number()) {
        throw std::runtime_error(std::string("Missing numeric field: ") + key);
    }
    return payload.at(key).get<double>();
}

double ReadNumberOr(const json& payload, const char* key, double fallback) {
    if (!payload.contains(key) || !payload.at(key).is_number()) return fallback;
    return payload.at(key).get<double>();
}

// ─────────────────────────────────────────────────────────────────────────────
// HTTP CLIENT
// ─────────────────────────────────────────────────────────────────────────────

struct HttpResponse {
    long status_code = 0;
    std::string body;
};

enum class HttpMethod { Get, Post };

struct BacktestComplete : std::exception {
    const char* what() const noexcept override { return "Backtest complete — all bars consumed"; }
};

class CurlRuntime {
public:
    CurlRuntime() {
        const CURLcode result = curl_global_init(CURL_GLOBAL_DEFAULT);
        if (result != CURLE_OK) {
            throw std::runtime_error(
                std::string("libcurl init failed: ") + curl_easy_strerror(result));
        }
    }
    ~CurlRuntime() { curl_global_cleanup(); }
    CurlRuntime(const CurlRuntime&) = delete;
    CurlRuntime& operator=(const CurlRuntime&) = delete;
};

class CurlHeaders {
public:
    CurlHeaders() = default;
    ~CurlHeaders() {
        if (headers_ != nullptr) curl_slist_free_all(headers_);
    }
    CurlHeaders(const CurlHeaders&) = delete;
    CurlHeaders& operator=(const CurlHeaders&) = delete;

    void Add(const std::string& value) {
        headers_ = curl_slist_append(headers_, value.c_str());
        if (headers_ == nullptr) throw std::runtime_error("Failed to append HTTP header.");
    }
    curl_slist* Get() const { return headers_; }

private:
    curl_slist* headers_ = nullptr;
};

class CurlRequest {
public:
    CurlRequest() : handle_(curl_easy_init()) {
        if (handle_ == nullptr) throw std::runtime_error("Failed to create CURL easy handle.");
    }
    ~CurlRequest() {
        if (handle_ != nullptr) curl_easy_cleanup(handle_);
    }
    CurlRequest(const CurlRequest&) = delete;
    CurlRequest& operator=(const CurlRequest&) = delete;

    HttpResponse Send(const std::string& url,
                      HttpMethod method,
                      const std::string& body,
                      const CurlHeaders& headers) {
        std::string response_body;

        curl_easy_setopt(handle_, CURLOPT_URL, url.c_str());
        curl_easy_setopt(handle_, CURLOPT_HTTPHEADER, headers.Get());
        curl_easy_setopt(handle_, CURLOPT_TIMEOUT, kRequestTimeoutSeconds);
        curl_easy_setopt(handle_, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(handle_, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(handle_, CURLOPT_TCP_KEEPALIVE, 1L);
        curl_easy_setopt(handle_, CURLOPT_ACCEPT_ENCODING, "");
        curl_easy_setopt(handle_, CURLOPT_WRITEFUNCTION, &CurlRequest::WriteCallback);
        curl_easy_setopt(handle_, CURLOPT_WRITEDATA, &response_body);

        if (method == HttpMethod::Post) {
            curl_easy_setopt(handle_, CURLOPT_POST, 1L);
            curl_easy_setopt(handle_, CURLOPT_POSTFIELDS, body.c_str());
            curl_easy_setopt(handle_, CURLOPT_POSTFIELDSIZE_LARGE,
                             static_cast<curl_off_t>(body.size()));
        } else {
            curl_easy_setopt(handle_, CURLOPT_POST, 0L);
            curl_easy_setopt(handle_, CURLOPT_HTTPGET, 1L);
        }

        const CURLcode result = curl_easy_perform(handle_);
        long status_code = 0;
        curl_easy_getinfo(handle_, CURLINFO_RESPONSE_CODE, &status_code);

        if (result != CURLE_OK) {
            throw std::runtime_error(
                std::string("HTTP request failed: ") + curl_easy_strerror(result));
        }

        return {.status_code = status_code, .body = std::move(response_body)};
    }

    static std::string Escape(const std::string& raw) {
        CurlRequest request;
        char* escaped = curl_easy_escape(request.handle_, raw.c_str(),
                                         static_cast<int>(raw.size()));
        if (escaped == nullptr) throw std::runtime_error("URL escaping failed.");
        std::string encoded(escaped);
        curl_free(escaped);
        return encoded;
    }

private:
    static std::size_t WriteCallback(void* contents, std::size_t size,
                                     std::size_t nmemb, void* user_data) {
        const std::size_t total_size = size * nmemb;
        auto* buffer = static_cast<std::string*>(user_data);
        buffer->append(static_cast<const char*>(contents), total_size);
        return total_size;
    }

    CURL* handle_ = nullptr;
};

// ─────────────────────────────────────────────────────────────────────────────
// API
// ─────────────────────────────────────────────────────────────────────────────

class TradingApi {
public:
    TradingApi(std::string backend, std::string api_key)
        : backend_(std::move(backend)), api_key_(std::move(api_key)) {}

    const std::string& Backend() const { return backend_; }
    const std::string& ApiKey() const  { return api_key_; }

    json GetSymbols() const { return RequestJson("/symbols",        HttpMethod::Get, false); }
    json GetTape()    const { return RequestJson("/tape",           HttpMethod::Get, false); }
    json GetAccount() const { return RequestJson("/account",        HttpMethod::Get, true);  }
    json GetGreeks()  const { return RequestJson("/account/greeks", HttpMethod::Get, true);  }

    json GetQuote(const std::string& symbol) const {
        const json tape = GetTape();
        if (!tape.contains(symbol))
            throw std::runtime_error("No tape entry for symbol: " + symbol);
        return tape.at(symbol);
    }

    json GetOptionChain(const std::string& underlying) const {
        return RequestJson("/options/chain/" + CurlRequest::Escape(underlying),
                           HttpMethod::Get, false);
    }

    json GetOptionQuote(const std::string& symbol) const {
        return RequestJson("/options/quote/" + CurlRequest::Escape(symbol),
                           HttpMethod::Get, false);
    }

    json PlaceOrder(const std::string& symbol,
                    const std::string& side,
                    double qty,
                    const std::string& order_type = "market",
                    std::optional<double> limit_price = std::nullopt) const {
        if (symbol.empty())
            throw std::runtime_error("Order symbol cannot be empty.");
        if (side != "buy" && side != "sell")
            throw std::runtime_error("Order side must be 'buy' or 'sell'.");
        if (order_type != "market" && order_type != "limit")
            throw std::runtime_error("Order type must be 'market' or 'limit'.");
        if (qty <= 0.0)
            throw std::runtime_error("Order quantity must be positive.");
        if (order_type == "limit" && !limit_price.has_value())
            throw std::runtime_error("Limit orders need a limit price.");

        json body = {
            {"symbol", symbol}, {"side", side},
            {"qty", qty},       {"order_type", order_type},
        };
        if (limit_price.has_value()) body["limit_price"] = *limit_price;

        const HttpResponse response = SendRequest("/order", HttpMethod::Post, true, body.dump());
        return ParseOrderResponse(response);
    }

    json Buy(const std::string& symbol, double qty,
             const std::string& order_type = "market",
             std::optional<double> limit_price = std::nullopt) const {
        return PlaceOrder(symbol, "buy", qty, order_type, limit_price);
    }

    json Sell(const std::string& symbol, double qty,
              const std::string& order_type = "market",
              std::optional<double> limit_price = std::nullopt) const {
        return PlaceOrder(symbol, "sell", qty, order_type, limit_price);
    }

private:
    HttpResponse SendRequest(const std::string& path, HttpMethod method,
                             bool include_api_key, const std::string& body = "") const {
        CurlHeaders headers;
        headers.Add("Content-Type: application/json");
        if (include_api_key) headers.Add("x-api-key: " + api_key_);

        CurlRequest request;
        return request.Send(backend_ + path, method, body, headers);
    }

    json RequestJson(const std::string& path, HttpMethod method,
                     bool include_api_key, const std::string& body = "") const {
        const HttpResponse response = SendRequest(path, method, include_api_key, body);

        if (response.status_code == 410) {
            throw BacktestComplete{};
        }

        if (response.status_code < 200 || response.status_code >= 300) {
            std::ostringstream oss;
            oss << path << " returned HTTP " << response.status_code;
            if (!response.body.empty()) oss << ": " << Shorten(response.body);
            throw std::runtime_error(oss.str());
        }

        try {
            return json::parse(response.body);
        } catch (const json::parse_error& error) {
            std::ostringstream oss;
            oss << "JSON parse failed for " << path << ": " << error.what();
            throw std::runtime_error(oss.str());
        }
    }

    static json ParseOrderResponse(const HttpResponse& response) {
        const bool success = response.status_code >= 200 && response.status_code < 300;

        if (response.body.empty()) {
            return {{"status", success ? "ok" : "error"},
                    {"http_status_code", response.status_code}};
        }

        try {
            json parsed = json::parse(response.body);
            if (parsed.is_object()) {
                parsed["http_status_code"] = response.status_code;
                return parsed;
            }
            return {{"status", success ? "ok" : "error"},
                    {"http_status_code", response.status_code},
                    {"body", parsed}};
        } catch (const json::parse_error&) {
            return {{"status", success ? "ok" : "error"},
                    {"http_status_code", response.status_code},
                    {"body", response.body}};
        }
    }

    std::string backend_;
    std::string api_key_;
};

// ─────────────────────────────────────────────────────────────────────────────
// STRATEGY - Trend Following
// ─────────────────────────────────────────────────────────────────────────────

struct SymbolState {
    double last_mid = 0.0;
    double fast_ema = 0.0;
    double slow_ema = 0.0;
    double entry_price = 0.0;
    double trailing_stop = 0.0;
    double position_qty = 0.0;
    int observations = 0;
    int cooldown = 0;
    std::string side = "none";
    bool initialized = false;
    bool in_position = false;
};

struct StrategyDecision {
    std::string action = "hold";
    std::string side   = "none";
    std::string reason = "waiting";
    double qty = 0.0;
};

double EmaAlpha(int period) {
    return 2.0 / (static_cast<double>(period) + 1.0);
}

double ComputeOrderQty(double mid, double notional) {
    if (mid <= 0.0 || notional <= 0.0) return 0.0;
    return std::max(1.0, std::floor(notional / mid));
}

bool OrderFilled(const json& response) {
    const std::string status = response.value("status", "");
    return status == "filled" || status == "ok";
}

void SeedPositionsFromAccount(const json& account,
                              const AppConfig& config,
                              std::unordered_map<std::string, SymbolState>& states) {
    if (!account.contains("positions") || !account.at("positions").is_object()) {
        throw std::runtime_error("Account payload does not contain a valid 'positions' object.");
    }

    const auto& positions = account.at("positions");
    for (const std::string& symbol : config.watchlist) {
        if (!positions.contains(symbol) || !positions.at(symbol).is_object()) continue;

        SymbolState& state = states[symbol];
        state.position_qty = ReadNumberOr(positions.at(symbol), "qty", 0.0);
        if (state.position_qty > 0.0) {
            state.in_position = true;
            state.side = "long";
            state.entry_price = ReadNumberOr(positions.at(symbol), "avg_cost", 0.0);
            state.trailing_stop = state.entry_price * (1.0 - config.stop_pct);
        } else if (state.position_qty < 0.0) {
            state.in_position = true;
            state.side = "short";
            state.entry_price = ReadNumberOr(positions.at(symbol), "avg_cost", 0.0);
            state.trailing_stop = state.entry_price * (1.0 + config.stop_pct);
        }
    }
}

void UpdateTrendState(SymbolState& state, const AppConfig& config, double mid) {
    const double fast_alpha = EmaAlpha(config.fast_period);
    const double slow_alpha = EmaAlpha(config.slow_period);

    state.last_mid = mid;
    if (!state.initialized) {
        state.fast_ema    = mid;
        state.slow_ema    = mid;
        state.observations = 1;
        state.initialized = true;
        return;
    }

    state.fast_ema = fast_alpha * mid + (1.0 - fast_alpha) * state.fast_ema;
    state.slow_ema = slow_alpha * mid + (1.0 - slow_alpha) * state.slow_ema;
    ++state.observations;
    if (state.cooldown > 0) --state.cooldown;

    if (state.in_position) {
        if (state.side == "long") {
            state.trailing_stop = std::max(state.trailing_stop, mid * (1.0 - config.stop_pct));
        } else if (state.side == "short") {
            state.trailing_stop = std::min(state.trailing_stop, mid * (1.0 + config.stop_pct));
        }
    }
}

StrategyDecision EvaluateTrendSignal(const SymbolState& state, const AppConfig& config) {
    if (!state.initialized || state.observations < config.slow_period) {
        return {"hold", "none", "warming_up", 0.0};
    }

    const double upper_band = state.slow_ema * (1.0 + config.trend_buffer_pct);
    const double lower_band = state.slow_ema * (1.0 - config.trend_buffer_pct);

    if (!state.in_position) {
        if (state.cooldown > 0)
            return {"hold", "none", "cooling_down", 0.0};
        if (state.fast_ema > upper_band)
            return {"buy",  "long",  "trend_up",   ComputeOrderQty(state.last_mid, config.trade_notional)};
        if (state.fast_ema < lower_band)
            return {"sell", "short", "trend_down",  ComputeOrderQty(state.last_mid, config.trade_notional)};
    }

    if (state.in_position && state.side == "long") {
        if (state.last_mid <= state.trailing_stop)
            return {"sell", "none", "trailing_stop", state.position_qty};
        if (state.fast_ema < lower_band)
            return {"sell", "none", "trend_bent",    state.position_qty};
    }

    if (state.in_position && state.side == "short") {
        if (state.last_mid >= state.trailing_stop)
            return {"buy", "none", "trailing_stop", std::abs(state.position_qty)};
        if (state.fast_ema > upper_band)
            return {"buy", "none", "trend_bent",    std::abs(state.position_qty)};
    }

    return {"hold", "none", "trend_intact", 0.0};
}

bool ApplyDecision(const std::string& symbol,
                   SymbolState& state,
                   const StrategyDecision& decision,
                   const TradingApi& api,
                   const AppConfig& config) {
    if (decision.action == "hold" || decision.qty <= 0.0) return false;

    if (config.live_trading) {
        constexpr int kMaxAttempts = 3;
        json response;
        bool filled = false;
        for (int attempt = 1; attempt <= kMaxAttempts; ++attempt) {
            try {
                response = decision.action == "buy"
                               ? api.Buy(symbol, decision.qty)
                               : api.Sell(symbol, decision.qty);
                if (OrderFilled(response)) { filled = true; break; }
                std::cout << symbol << " | attempt " << attempt << " not filled, retrying...\n";
            } catch (const std::exception& e) {
                std::cout << symbol << " | attempt " << attempt << " threw: " << e.what() << '\n';
            }
            if (attempt < kMaxAttempts)
                std::this_thread::sleep_for(std::chrono::seconds(5));
        }

        std::cout << symbol << " | live " << decision.action
                  << " | qty=" << decision.qty
                  << " | response=" << response.dump() << '\n';

        if (!filled) {
            std::cout << symbol << " | order failed after " << kMaxAttempts << " attempts, state unchanged\n";
            return false;
        }
    } else {
        std::cout << symbol << " | paper " << decision.action
                  << " | qty="    << decision.qty
                  << " | reason=" << decision.reason
                  << " | side="   << decision.side << '\n';
    }

    if (decision.side != "none") {
        state.in_position  = true;
        state.side         = decision.side;
        state.position_qty = (decision.side == "long" ? decision.qty : -decision.qty);
        state.entry_price  = state.last_mid;
        state.trailing_stop = (decision.side == "long"
                                   ? state.last_mid * (1.0 - config.stop_pct)
                                   : state.last_mid * (1.0 + config.stop_pct));
    } else {
        state.in_position  = false;
        state.side         = "none";
        state.position_qty = 0.0;
        state.entry_price  = 0.0;
        state.trailing_stop = 0.0;
        state.cooldown     = 3;
    }

    return true;
}

// ─────────────────────────────────────────────────────────────────────────────
// DISPLAY
// ─────────────────────────────────────────────────────────────────────────────

void PrintSymbolsSummary(const json& payload) {
    if (!payload.contains("symbols") || !payload.at("symbols").is_array()) {
        throw std::runtime_error("Symbols payload does not contain a valid 'symbols' array.");
    }
    const auto& symbols = payload.at("symbols");
    std::cout << "Tradable symbols: " << symbols.size() << '\n';
    const std::size_t preview = std::min<std::size_t>(10, symbols.size());
    for (std::size_t i = 0; i < preview; ++i) {
        std::cout << "  " << symbols.at(i).get<std::string>() << '\n';
    }
}

void PrintWatchlistQuotes(const json& tape, const std::vector<std::string>& watchlist) {
    std::cout << std::fixed << std::setprecision(4);
    for (const std::string& symbol : watchlist) {
        if (!tape.contains(symbol) || !tape.at(symbol).is_object()) {
            std::cout << symbol << " | missing from tape\n";
            continue;
        }
        const auto& quote = tape.at(symbol);
        std::cout << symbol
                  << " | bid="    << ReadNumber(quote, "bid")
                  << " | ask="    << ReadNumber(quote, "ask")
                  << " | mid="    << ReadNumber(quote, "mid")
                  << " | volume=" << ReadNumber(quote, "volume")
                  << " | adv="    << ReadNumber(quote, "adv")
                  << '\n';
    }
}

void PrintAccountSummary(const json& payload) {
    const double cash   = ReadNumber(payload, "cash");
    const double equity = ReadNumber(payload, "equity");

    if (!payload.contains("positions") || !payload.at("positions").is_object()) {
        throw std::runtime_error("Account payload does not contain a valid 'positions' object.");
    }
    const auto& positions = payload.at("positions");

    std::cout << std::fixed << std::setprecision(2);
    std::cout << "Cash:   $" << cash   << '\n';
    std::cout << "Equity: $" << equity << '\n';
    std::cout << "Positions: " << positions.size() << '\n';
    for (auto it = positions.begin(); it != positions.end(); ++it) {
        if (!it.value().is_object()) continue;
        std::cout << "  " << it.key()
                  << " | qty="      << ReadNumber(it.value(), "qty")
                  << " | avg_cost=" << ReadNumber(it.value(), "avg_cost")
                  << '\n';
    }
}

void PrintGreeksSummary(const json& payload) {
    if (!payload.contains("total") || !payload.at("total").is_object()) {
        throw std::runtime_error("Greeks payload does not contain a valid 'total' object.");
    }
    const auto& total = payload.at("total");
    std::cout << std::fixed << std::setprecision(4);
    std::cout << "Delta=" << ReadNumber(total, "delta")
              << " | Gamma=" << ReadNumber(total, "gamma")
              << " | Vega="  << ReadNumber(total, "vega")
              << '\n';
}

template <typename Fn>
bool RunSection(const std::string& title, Fn&& fn) {
    std::cout << "\n[" << title << "]\n";
    try {
        fn();
        return true;
    } catch (const std::exception& error) {
        std::cerr << title << " failed: " << error.what() << '\n';
        return false;
    }
}

void PrintStrategyBanner(const AppConfig& config) {
    std::cout << "Mode: " << (config.live_trading ? "LIVE" : "PAPER") << '\n';
    std::cout << "Fast EMA: " << config.fast_period
              << " | Slow EMA: " << config.slow_period
              << " | Stop: "     << config.stop_pct * 100.0 << "%"
              << " | Buffer: "   << config.trend_buffer_pct * 100.0 << "%"
              << " | Notional: $" << std::fixed << std::setprecision(2)
              << config.trade_notional << '\n';
}

void PrintStrategyState(const std::string& symbol,
                        const SymbolState& state,
                        const StrategyDecision& decision) {
    std::cout << std::fixed << std::setprecision(4);
    std::cout << symbol
              << " | mid="  << state.last_mid
              << " | fast=" << state.fast_ema
              << " | slow=" << state.slow_ema
              << " | stop=" << state.trailing_stop
              << " | pos="  << (state.in_position ? state.side : "flat")
              << " | plan=" << decision.action
              << " (" << decision.reason << ")"
              << '\n';
}

// ─────────────────────────────────────────────────────────────────────────────
// MAIN LOOP
// ─────────────────────────────────────────────────────────────────────────────

void WaitForServer(const TradingApi& api) {
    int attempt = 0;
    while (true) {
        try {
            api.GetSymbols();
            if (attempt > 0) std::cout << "\nServer is up. Starting strategy.\n";
            return;
        } catch (const std::exception&) {
            if (attempt == 0) {
                std::cout << "Waiting for server to come online";
                std::cout.flush();
            }
            ++attempt;
            std::cout << '.';
            std::cout.flush();
            std::this_thread::sleep_for(std::chrono::seconds(30));
        }
    }
}

void RunTrendStrategy(const TradingApi& api, const AppConfig& config) {
    std::unordered_map<std::string, SymbolState> states;
    for (const std::string& symbol : config.watchlist) {
        states.emplace(symbol, SymbolState{});
    }

    PrintStrategyBanner(config);
    if (!config.live_trading) {
        std::cout << "Paper mode is on, so the account keeps its lunch money for now.\n";
    } else {
        std::cout << "Live mode is armed. we only dance if /account tells us where our feet are.\n";
        const json account = api.GetAccount();
        SeedPositionsFromAccount(account, config, states);
    }

    const int total_cycles =
        config.iterations == 0 ? std::numeric_limits<int>::max() : config.iterations;

    for (int cycle = 1; cycle <= total_cycles; ++cycle) {
        std::cout << "\n[Strategy Cycle " << cycle << "]\n";

        try {
            const json tape = api.GetTape();

            for (const std::string& symbol : config.watchlist) {
                if (!tape.contains(symbol) || !tape.at(symbol).is_object()) {
                    std::cout << symbol << " | tape ghosted us this cycle\n";
                    continue;
                }

                SymbolState& state = states.at(symbol);
                UpdateTrendState(state, config, ReadNumber(tape.at(symbol), "mid"));
                StrategyDecision decision = EvaluateTrendSignal(state, config);

                PrintStrategyState(symbol, state, decision);
                ApplyDecision(symbol, state, decision, api, config);
            }
        } catch (const BacktestComplete&) {
            std::cout << "\nBacktest complete — all bars consumed.\n";
            return;
        } catch (const std::exception& error) {
            std::cerr << "Strategy cycle " << cycle << " failed: " << error.what() << '\n';
            std::cerr << "Retrying in 60s (market may be closed)...\n";
            std::this_thread::sleep_for(std::chrono::seconds(60));
        }

        if (cycle == total_cycles) break;
        if (config.poll_seconds > 0) {
            std::this_thread::sleep_for(std::chrono::seconds(config.poll_seconds));
        }
    }
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// MAIN
// ─────────────────────────────────────────────────────────────────────────────

int main(int argc, char** argv) {
    try {
        const AppConfig config = ParseArgs(argc, argv);
        ValidateConfig(config);

        const LockFile lock("/tmp/trading_sanity_check.lock");
        const CurlRuntime curl_runtime;
        const TradingApi api(config.backend, config.api_key);

        std::cout << std::unitbuf;
        std::cout << "Backend: " << api.Backend() << '\n';
        std::cout << "Team: " << api.ApiKey() << '\n';

        WaitForServer(api);

        int failures = 0;

        if (!RunSection("Symbols", [&api]() { PrintSymbolsSummary(api.GetSymbols()); }))
            ++failures;

        if (!RunSection("Tape", [&api, &config]() {
                PrintWatchlistQuotes(api.GetTape(), config.watchlist);
            }))
            ++failures;

        if (!RunSection("Strategy", [&api, &config]() { RunTrendStrategy(api, config); }))
            ++failures;

        return failures == 0 ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << "Fatal error: " << error.what() << '\n';
        return 1;
    }
}
