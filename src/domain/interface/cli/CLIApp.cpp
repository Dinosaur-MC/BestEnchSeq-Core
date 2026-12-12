#include "domain/interface/cli/CLIApp.h"
#include "domain/interface/cli/CtrlInterrupt.h"
#include "AppConfig.h"
#include "domain/interface/cli/EnchParser.h"
#include "domain/interface/cli/InventoryParser.h"
#include "domain/interface/cli/InventorySchema.h"
#include "domain/interface/cli/ItemParser.h"
#include "domain/interface/BesqContext.h"
#include "domain/business/types/EnchInfo.h"
#include "common/CommonTypes.h"
#include "common/i18n/Language.h"
#include "common/i18n/LocaleDetector.h"
#include "common/utils/cli/CLIParser.hpp"
#include "BuildConfig.h"
#include "common/utils/StringUtils.hpp"
#include "common/utils/EnvUtil.hpp"
#include "common/log/log.hpp"
#include "domain/algorithm/types/ConfigTypes.h"
#include "domain/orchestration/components/OutputFormatter.h"
#include "domain/orchestration/components/DatapackExporter.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>

// ============================================================================
// CLIApp — Application runner
// ============================================================================

namespace {

/// 组合 profile key：逗号分隔 + trim + 忽略空段。单段 = 单 profile。
/// 定义在 run() 之前（run 的 profile selection 使用）。
std::vector<std::string> split_profile_members(const std::string& value) {
    std::vector<std::string> members;
    for (const auto& seg : string_utils::split(value, ',')) {
        std::string m = string_utils::trim(seg);
        if (!m.empty())
            members.push_back(std::move(m));
    }
    return members;
}

/// set_dir 持久化：read-modify-write config.json（保留未知字段；best-effort）。
void persist_dir_settings(bool profile, const std::string& dir) {
    Json o = AppConfig::load_config_file();
    if (!o.is_valid() || o.type() != JsonType::Object)
        o = Json::object();
    o[profile ? "profiles_dir" : "algo_dir"] = Json(dir);
    AppConfig::save_config_file(o);
}

/// 对齐列表格渲染（inspect text 形态）：表头 + 分隔行 + 行；列宽自适应。
/// 数值列右对齐（最后一列起，按列内容全部为整数字符串判定——简化：id/name 类左对齐，
/// 其余右对齐由调用方传 align 标记）。
void print_aligned_table(const std::vector<std::string>& headers,
                         const std::vector<std::vector<std::string>>& rows,
                         const std::vector<bool>& numeric) {
    const size_t cols = headers.size();
    std::vector<size_t> width(cols, 0);
    for (size_t c = 0; c < cols; ++c) width[c] = headers[c].size();
    for (const auto& row : rows)
        for (size_t c = 0; c < cols && c < row.size(); ++c)
            width[c] = std::max(width[c], row[c].size());
    auto line = [&](const std::vector<std::string>& cells) {
        std::string l;
        for (size_t c = 0; c < cols; ++c) {
            const std::string cell = c < cells.size() ? cells[c] : "";
            if (c > 0) l += "  ";
            if (numeric[c]) l += std::string(width[c] - cell.size(), ' ') + cell;
            else { l += cell; l += std::string(width[c] - cell.size(), ' '); }
        }
        return l;
    };
    std::cout << line(headers) << "\n";
    for (size_t c = 0; c < cols; ++c) { if (c > 0) std::cout << "  "; for (size_t i = 0; i < width[c]; ++i) std::cout << '-'; }
    std::cout << "\n";
    for (const auto& row : rows) std::cout << line(row) << "\n";
}

// ============================================================================
// tty 控制循环（spec §3.1/§3.3/§3.4/§3.5；plan Task 2）——仅 stdin_is_tty()
// 时调用；非 tty 保持主线程同步 solve（零回归）。
// ============================================================================

/// 唯一时间戳后缀（^S checkpoint 文件名唯一性；steady_clock 毫秒，跨平台）。
std::string unique_ts_suffix() {
    return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch()).count());
}

/// tty 控制循环一次求解的结果：solver 线程产出 result/mode；循环附加
/// interrupted（粘性中断事实）+ progress（中断时最后观察到的进度 0..1，
/// 主线程 join 后独占赋值——见 run_solve_control_loop N1 注记）。
struct SolveRunOutcome {
    SolveResult result;
    AlgorithmMode mode = AlgorithmMode::direct;
    bool interrupted = false;
    double progress = 0.0;
};

/// 实时进度行刷新（spec §3.4）：`\r<模板>: <pct>% (<elapsed>s)` 单行 +
/// \033[K 清尾（模板本地化一次，数字实时；elapsed = steady_clock 秒）。
/// 返回本次观察到的进度（0..1），供中断摘要使用。
double refresh_progress_line(BesqContext& ctx, const std::string& tpl,
                             std::chrono::steady_clock::time_point start) {
    const auto prog = ctx.solve_progress();
    const int pct = static_cast<int>(prog.progress * 100.0 + 0.5);
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now() - start).count();
    std::cout << "\r" << tpl << ": " << pct << "% (" << secs << "s)\033[K" << std::flush;
    return prog.progress;
}

/// ^S（Paused）checkpoint 持久化（spec §3.5）：自动路径
/// `<BESQ_STATE_DIR>/solve-<unique>.ckpt`。BESQ_STATE_DIR 解析与
/// AlgorithmExecutor/WebSolveService 同源（AppConfig::get().state_dir：
/// env BESQ_STATE_DIR > 默认 <exe_dir>/states——config.json 层不读
/// state_dir，仅 lang/log/profiles_dir/algo_dir 从 config.json 读取）。
/// 成功 → stderr 消息（完整路径 + `--resume <path>` 命令）；失败 → 错误消息，
/// 保持 Paused（save_solve_state 仅 Paused 态合法）。
void save_checkpoint(BesqContext& ctx) {
    const auto& cfg = AppConfig::get();
    std::filesystem::path dir(cfg.state_dir);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::string path = (dir / ("solve-" + unique_ts_suffix() + ".ckpt")).string();
    if (ctx.save_solve_state(path))
        std::cerr << "\n" << tr_fmt("cli.msg.solve_checkpoint_saved", path) << std::endl;
    else
        std::cerr << "\n" << tr_fmt("cli.msg.solve_checkpoint_failed", path) << std::endl;
}

/// 控制循环求解（spec §3.1；仅 tty 调用）：solver 线程跑 \p solver（solve /
/// solve_from_checkpoint），主线程 ~200ms 循环——进度刷新 → 请求消费
/// （exchange + 状态机裁决，T1 N5 粘性中断优先）→ stdin 控制字符映射置位 →
/// 完成检测。循环退出 join + 清行（\r\033[K）；StdinCtrlGuard 包住求解期间
/// （构造先于 solver 启动、析构在 join 后——终端原始化按求解周期恢复）；
/// g_solve_active 求解活跃门控同步置位/清位（T1 N1 修正）。
/// 完成检测 = solver 线程结束（唯一权威信号）：solve_progress().state 在
/// 启动竞态下 handle 未发布会误报 Idle、Paused 态下会误退出——故不依赖
/// （见 task-2-report 偏差注记）。中断事实（粘性标志）随时 break +
/// 幂等 abort_solve 兜底（handler 在本周期消费后置位的情形），保证 join 尽快
/// 返回。solver 异常捕获后于 join 后在主线程重抛（异常语义与非 tty 一致）。
SolveRunOutcome run_solve_control_loop(BesqContext& ctx,
                                       const std::function<SolveRunOutcome()>& solver) {
    cli_ctrl::StdinCtrlGuard guard;              // 终端原始化（非 tty no-op）
    cli_ctrl::g_solve_active.store(true);        // 门控（N1）：handler 可拦截 ^C

    std::atomic<bool> solver_done{false};
    std::exception_ptr solver_ex;
    SolveRunOutcome outcome;
    std::thread solver_thread([&] {
        try {
            outcome = solver();
        } catch (...) {
            solver_ex = std::current_exception();
        }
        solver_done.store(true);
    });

    const auto start = std::chrono::steady_clock::now();
    const std::string progress_tpl = tr("cli.msg.solve_progress");
    // N1（T2 review 发现，binding）：进度由主线程局部变量观测——solver 线程
    // 并发写整个 outcome（`outcome = solver()`），主线程若同时写
    // outcome.progress（非原子 double 成员）即构成双写数据竞争（正式 UB，
    // x86-64 对齐 8B 下良性，但 sanitizer/架构可见）。join 后才把最后观测值
    // 写回 outcome.progress（solver 线程已终止，无竞争）——中断摘要因此显示
    // 真实最后观测进度而非结构赋值覆盖的 0。
    double last_progress = 0.0;
    bool paused = false;
    while (true) {
        // 1. 实时进度行（Paused 期间冻结——暂停提示不被覆盖）
        if (!paused)
            last_progress = refresh_progress_line(ctx, progress_tpl, start);

        // 2. 请求消费 + 状态机（spec §3.3；T1 N5：粘性中断优先于槽位请求）
        const bool sticky = cli_ctrl::g_solve_interrupted.load();
        const auto req = cli_ctrl::g_solve_control.exchange(cli_ctrl::SolveControlRequest::None);
        switch (cli_ctrl::decide_solve_control(req, sticky, paused)) {
            case cli_ctrl::SolveControlAction::Abort:
                cli_ctrl::g_solve_interrupted.store(true);
                ctx.abort_solve();
                break;
            case cli_ctrl::SolveControlAction::Pause:
                ctx.pause_solve();               // 阻塞到 quiesced → state Paused
                paused = true;
                last_progress = ctx.solve_progress().progress;
                // 一次性 stderr 提示（不换行——回 Running 后进度行 \r 覆盖，
                // 裁决：清/覆盖）
                std::cerr << tr_fmt("cli.msg.solve_paused",
                                    std::chrono::duration_cast<std::chrono::seconds>(
                                        std::chrono::steady_clock::now() - start).count())
                          << std::flush;
                break;
            case cli_ctrl::SolveControlAction::Resume:
                ctx.resume_solve();
                paused = false;
                break;
            case cli_ctrl::SolveControlAction::Save:
                save_checkpoint(ctx);            // 保持 Paused
                break;
            case cli_ctrl::SolveControlAction::None:
                break;
        }

        // 3. stdin 控制字符 → 请求（T1 review N4：忽略 Windows 扩展键首字节
        //    0xE0/0x00——组合键扫描码后续字节无映射，逐周期自然丢弃）
        char c = 0;
        if (cli_ctrl::try_read_stdin_char(c)) {
            if (c != '\xE0' && c != '\x00') {
                if (const auto mapped = cli_ctrl::map_ctrl_char(c); mapped)
                    cli_ctrl::g_solve_control.store(*mapped);
            }
        }

        // 4. 完成检测（粘性中断即 break——幂等 abort 兜底 join 尽快返回）
        if (cli_ctrl::g_solve_interrupted.load()) {
            ctx.abort_solve();
            break;
        }
        if (solver_done.load())
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    solver_thread.join();                        // 先于 guard 析构 / 门控清除
    cli_ctrl::g_solve_active.store(false);       // 门控（N1）：join 后不再拦截
    std::cout << "\r\033[K" << std::flush;       // 清行（spec §3.4 结束清理）
    // join 后再读粘性标志（handler 迟到置位不丢中断事实）；摘要后由调用方复位
    outcome.interrupted = cli_ctrl::g_solve_interrupted.load();
    outcome.progress = last_progress;   // N1：join 后主线程独占赋值（无竞争）
    if (solver_ex)
        std::rethrow_exception(solver_ex);
    return outcome;
}

} // namespace

CLIApp::CLIApp()
    : _ctx()
{
    _ctx.load_builtin();
    // ^C 拦截门控（T1 review N1 修正）：求解活跃标志 g_solve_active 由 tty
    // 控制循环（run_solve_control_loop）置位/清位——platform handler 经
    // solve_interrupt_gate 读它（纯原子 bool），无需 ctx 指针注册。
}

CLIApp::~CLIApp() {
    // RAII safety net: whatever path run() took (including exceptions thrown
    // mid-run), flush CLI output + drain the async Logger queue while this
    // process is still alive.  The implicit flush at process exit is
    // unreliable here — see flush_output().  Runs after every per-feature
    // flush, so it is normally a no-op; it exists to catch the paths where
    // run() returns/throws without printing a banner.
    flush_output();
}

void CLIApp::flush_output() noexcept {
    // None of these can realistically throw (cout/cerr exceptions are disabled
    // by default; besq::log::flush is a bounded busy-wait), but the dtor must
    // stay noexcept, so swallow anything that does.
    try {
        besq::log::flush();   // async Logger's queued console mirror lines
        std::cout.flush();    // the CLI's own buffered output
        std::cerr.flush();    // belt-and-suspenders (cerr is unit-buffered)
    } catch (...) {}
}

// ============================================================================
// apply_lang — Select language from env / locale / CLI flag
// ============================================================================

void CLIApp::apply_lang(int argc, char* argv[]) {
    auto& lang_mgr = LanguageManager::instance();

    // 1. Select base language from BESQ_LANG env var or system locale.
    //    LanguageManager::select() handles case/_/- normalization internally
    //    and will try to load from langs/ on demand.
    std::string base_code = get_env<std::string>("BESQ_LANG", detect_system_locale());
    if (!lang_mgr.select(base_code))
        lang_mgr.select(lang_mgr.resolve_locale(base_code));

    // 2. --lang CLI flag override — 仅顶层：遇到命令名 token 即停止扫描
    //    （下游 --lang 不再识别；值恰为命令名的选项值可能误停——罕见，回退
    //    config.json / BESQ_LANG）。
    static constexpr std::string_view kSubcommands[] = {
        "solve", "calc", "profile", "algo", "algorithm", "serve",
    };
    for (int i = 1; i < argc; ++i) {
        std::string_view a(argv[i]);
        for (auto c : kSubcommands)
            if (a == c)
                return;   // 子命令已出现：其后的 --lang 不识别
        std::string override_code;
        if (a.starts_with("--lang="))
            override_code = std::string(a.substr(7));
        else if (a == "--lang" && i + 1 < argc)
            override_code = argv[i + 1];
        else
            continue;

        if (!lang_mgr.select(override_code)) {
            auto avail = lang_mgr.available();
            std::string avail_str = string_utils::join(avail, ", ");
            std::cerr << tr_fmt("cli.err.invalid_lang", override_code, avail_str) << std::endl;
        }
        break;
    }
}

int CLIApp::run(int argc, char* argv[]) {
    // Note: apply_lang() is called by main.cpp before run(), so the
    // correct language is already selected when we get here.

    // 1. Parse CLI args
    auto config = CLIApp::parse(argc, argv);

    // CLI console logging: OFF by default (silent — diagnostics go to the
    // log files only); --verbose turns it on.  An explicit BESQ_LOG_CONSOLE
    // env wins over the default.  For machine formats (json/compact) verbose
    // only opens Warn+ (stderr) so stdout stays parseable; text mode opens
    // Debug+.
    {
        auto& cfg = AppConfig::get();
        if (!config.verbose && get_env_str("BESQ_LOG_CONSOLE").empty())
            cfg.log_console = false;
        if (config.verbose) {
            cfg.log_console = true;
            cfg.log_console_level = (config.format == "text") ? 0 : 2;
        }
        setup_logger(cfg.logger_config());
    }

    // Re-select language if --lang was explicitly set
    // (LanguageManager::select handles case/_/- normalization)
    if (!config.lang.empty()) {
        auto& lang_mgr = LanguageManager::instance();
        if (!lang_mgr.select(config.lang))
            lang_mgr.select(lang_mgr.resolve_locale(config.lang));
    }

    if (config.help) {
        std::cout << help_text(argv[0], config.command_path) << std::endl;
        return 0;
    }
    if (config.version) {
        std::cout << BESQ_PROJECT_NAME << " v" << BESQ_VERSION << std::endl;
        return 0;
    }
    if (config.brief_usage) {
        return 0;
    }

    // ── 子命令分派 ──
    switch (config.cmd) {
        case Config::Cmd::profile: return run_profile(config);
        case Config::Cmd::algo:    return run_algo(config);
        default: break;   // solve
    }

    // 1b. --list-langs: language-only listing — NO domain auto-load (which
    //     would parse profiles/plugins and surface unrelated warnings, e.g.
    //     a broken datapack in the profiles dir).  Only the on-disk langs
    //     directory (AppConfig.langs_dir) is pre-registered (missing → silent).
    if (config.list_langs) {
        const std::string langs_dir = AppConfig::get().langs_dir;
        if (!langs_dir.empty()) {
            LanguageManager::instance().set_langs_dir(langs_dir);
            LanguageManager::instance().load_all_from_disk();
        }
        auto langs = LanguageManager::instance().available();
        std::cout << tr_fmt("cli.msg.list_langs", langs.size()) << "\n";
        for (const auto& l : langs)
            std::cout << "  " << l << "\n";
        flush_output();
        return 0;
    }

    // 2. Domain-wide auto-load (built-in → profiles → algorithms → langs).
    //    The info-only flags that used to skip it (--list-profiles /
    //    --list-algorithms) moved to the profile/algo subcommands (Task 5),
    //    so the solve domain always auto-loads.
    _ctx.auto_load();

    // Algorithm name early validation (U10)
    if (!config.algorithm.empty() && !config.help && !config.version) {
        auto algos = _ctx.list_algorithms();
        if (std::find(algos.begin(), algos.end(), config.algorithm) == algos.end()) {
            std::string avail_str;
            for (size_t i = 0; i < algos.size(); ++i) {
                if (i > 0) avail_str += ", ";
                avail_str += algos[i];
            }
            throw std::runtime_error(tr_fmt("pipeline.err.unknown_algo",
                config.algorithm, avail_str));
        }
    }

    // 3. Profile selection
    //    auto_load() (step 2) already scanned `<exe_dir>/profiles` (safe
    //    no-op when missing).  activate_profile must run before any
    //    inventory solve so the task's enchantments resolve correctly.
    //    Profile 目录：持久化 profiles_dir（set_dir / BESQ_PROFILES_DIR）> 默认
    {
        const std::string pdir = AppConfig::get().profiles_dir;
        if (!pdir.empty())
            _ctx.set_profiles_dir(pdir);
    }
    _ctx.load_profiles();
    if (config.profile) {
        auto members = split_profile_members(*config.profile);
        if (members.size() > 1)
            _ctx.activate_profile_group(std::move(members));
        else if (members.size() == 1)
            _ctx.activate_profile(members.front());
        // 空组合 → 保持默认（builtin:vanilla）
    }

    // 中断检测 + 结果输出（solve/resume 共用，spec §3.6）：
    //   被中断 → stderr 摘要（至少耗时 + 进度）→ exit 1；**先于** unreachable
    //   判断（不落入误报）；摘要后复位（下轮干净）。
    //   \p check_unreachable 仅 solve 传 true（resume 原路径无 unreachable
    //   判断——非 tty resume 保持逐字节不变）。
    const auto finish = [&](const SolveRunOutcome& out, bool check_unreachable) -> int {
        if (out.interrupted) {
            std::cerr << tr_fmt("cli.msg.solve_interrupted", out.result.computation_time_ms,
                                static_cast<int>(out.progress * 100.0 + 0.5)) << std::endl;
            cli_ctrl::reset_solve_interrupted();
            flush_output();
            return 1;
        }
        // When the pipeline determines the target is unreachable (conflicting
        // enchantments, missing prerequisites, etc.), it returns an empty
        // solution set.  Surface this to the user instead of printing nothing.
        if (check_unreachable && !out.result.success && out.result.solutions.empty())
            throw std::runtime_error(tr("cli.err.unreachable_target"));
        auto output = _ctx.format(out.result, out.mode, config.format);
        if (config.output) {
            std::ofstream out_file(*config.output);
            if (!out_file) throw std::runtime_error(
                tr_fmt("main.err.output_failed", *config.output));
            out_file << output;
        } else {
            std::cout << output;
        }
        cli_ctrl::reset_solve_interrupted();
        flush_output();
        return 0;
    };

    // 4. Resume from checkpoint (self-contained: no target/source needed)
    if (config.resume) {
        if (cli_ctrl::stdin_is_tty()) {
            // tty 交互路径：控制循环（进度 + 状态机 + 中断检测）包裹
            // solve_from_checkpoint（spec §3.1 同款）。
            const SolveRunOutcome out = run_solve_control_loop(_ctx, [&]() -> SolveRunOutcome {
                SolveRunOutcome o;
                auto ck = _ctx.solve_from_checkpoint(*config.resume);
                o.result = ck.result;
                o.mode = ck.mode;
                return o;
            });
            return finish(out, /*check_unreachable=*/false);
        }
        {
            auto ck = _ctx.solve_from_checkpoint(*config.resume);
            SolveRunOutcome out;
            out.result = ck.result;
            out.mode = ck.mode;
            return finish(out, /*check_unreachable=*/false);
        }
    }

    // 5. Solve
    if (!config.target.empty() || config.input) {
        SolveRequest request = CLIApp::build_solve_request(config, _ctx);

        OutputFormatter::set_show_nsid(config.verbose);

        if (cli_ctrl::stdin_is_tty()) {
            // tty 交互路径：solver 线程 + 主线程控制循环（spec §3.1）
            const SolveRunOutcome out = run_solve_control_loop(_ctx, [&]() -> SolveRunOutcome {
                SolveRunOutcome o;
                o.result = _ctx.solve(request);
                o.mode = request.mode;
                return o;
            });
            return finish(out, /*check_unreachable=*/true);
        }
        {
            SolveRunOutcome out;
            out.result = _ctx.solve(request);
            out.mode = request.mode;
            return finish(out, /*check_unreachable=*/true);
        }
    }

    return 0;
}

// ============================================================================
// profile / algo 子命令处理器
// ============================================================================

int CLIApp::run_profile(const Config& config) {
    // set_dir 持久化的目录优先于默认
    const std::string pdir = AppConfig::get().profiles_dir;
    if (!pdir.empty())
        _ctx.set_profiles_dir(pdir);

    switch (config.profile_action) {
        case Config::ProfileAction::list: {
            _ctx.load_profiles();
            auto profiles = _ctx.list_profiles();
            std::cout << tr_fmt("cli.msg.list_profiles", profiles.size()) << "\n";
            for (const auto& p : profiles)
                std::cout << "  " << p << "\n";
            flush_output();
            return 0;
        }
        case Config::ProfileAction::set_dir: {
            if (config.profile_target.empty())
                throw std::runtime_error(tr("cli.err.empty_dir"));
            persist_dir_settings(true, config.profile_target);
            _ctx.set_profiles_dir(config.profile_target);
            std::cout << tr_fmt("cli.msg.dir_set", config.profile_target) << "\n";
            flush_output();
            return 0;
        }
        case Config::ProfileAction::import: {
            if (_ctx.composite_active())
                throw std::runtime_error(tr("cli.err.composite_readonly"));
            _ctx.load_profiles();
            _ctx.import_profile(config.profile_target);
            flush_output();
            return 0;
        }
        case Config::ProfileAction::export_: {
            if (config.export_format == "datapack") {
                if (config.export_file.empty() || config.export_file == "-")
                    throw std::runtime_error(tr("cli.err.export_dir_required"));
                _ctx.load_profiles();
                if (!config.export_profile.empty()) {
                    if (!_ctx.profile_exists(config.export_profile))
                        throw std::runtime_error(tr_fmt("cli.err.profile_not_found", config.export_profile));
                    _ctx.activate_profile(config.export_profile);
                }
                // 导出 active profile 的 own data（激活后取）
                const Profile& p = _ctx.profile(_ctx.active_profile());
                std::string error;
                orchestration::ExportError code = orchestration::ExportError::none;
                if (!orchestration::DatapackExporter::export_profile(p, config.export_file, error, code)) {
                    if (code == orchestration::ExportError::not_empty)
                        throw std::runtime_error(tr_fmt("cli.err.export_dir_not_empty", config.export_file));
                    throw std::runtime_error(error.empty()
                        ? tr_fmt("main.err.export_failed", config.export_file) : error);
                }
                LOG_INFO("%s", tr_fmt("main.msg.profile_exported", config.export_file).c_str());
                flush_output();
                return 0;
            }
            if (config.export_format != "json" && config.export_format != "csv")
                throw std::runtime_error(tr_fmt("cli.err.invalid_value", config.export_format));
            _ctx.load_profiles();
            if (!config.export_profile.empty()) {
                if (!_ctx.profile_exists(config.export_profile))
                    throw std::runtime_error(tr_fmt("cli.err.profile_not_found", config.export_profile));
                _ctx.activate_profile(config.export_profile);
            }
            if (config.export_format == "json") {
                std::string json = _ctx.export_profile_to_string();
                if (config.export_file.empty() || config.export_file == "-") {
                    std::cout << json << "\n";
                    flush_output();
                } else {
                    std::ofstream out(config.export_file);
                    if (!out) throw std::runtime_error(
                        tr_fmt("main.err.export_failed", config.export_file));
                    out << json;
                    flush_output();
                }
            } else {   // csv：extension-driven（现有 export_profile）
                if (config.export_file.empty() || config.export_file == "-")
                    throw std::runtime_error(tr_fmt("cli.err.invalid_value", "-"));
                bool ok = _ctx.export_profile(config.export_file);
                if (!ok) throw std::runtime_error(
                    tr_fmt("main.err.export_failed", config.export_file));
                flush_output();
            }
            return 0;
        }
        case Config::ProfileAction::info: {
            _ctx.load_profiles();
            if (!_ctx.profile_exists(config.profile_target))
                throw std::runtime_error(tr_fmt("cli.err.profile_not_found", config.profile_target));
            ProfileMeta meta = _ctx.profile_metadata(config.profile_target);
            std::cout << meta.name << "\n";
            if (!meta.description.empty()) std::cout << "  " << meta.description << "\n";
            std::cout << "  version: " << (meta.version.empty() ? std::string("-") : meta.version) << "\n";
            std::cout << "  mc_version: " << (meta.mc_version.empty() ? std::string("-") : meta.mc_version) << "\n";
            if (!meta.release_tag.empty()) std::cout << "  tag: " << meta.release_tag << "\n";
            std::cout << "  enchantments: " << meta.ench_count
                      << "  equipment: " << meta.eq_count
                      << "  tags: " << meta.tag_count << "\n";
            flush_output();
            return 0;
        }
        case Config::ProfileAction::publish: {
            if (config.profile_target.empty())
                throw std::runtime_error(tr_fmt("cli.err.profile_not_found", ""));
            std::string version = config.publish_version.empty() ? "dev" : config.publish_version;
            std::string tag     = config.publish_tag;
            std::string out     = config.profile_target + ".json";
            bool ok = _ctx.publish_profile(config.profile_target, version, tag, out);
            if (!ok)
                throw std::runtime_error(tr_fmt("main.err.publish_failed", config.profile_target));
            LOG_INFO("%s", tr_fmt("main.msg.published", out).c_str());
            flush_output();
            return 0;
        }
        case Config::ProfileAction::inspect: {
            if (config.inspect_format != "text" && config.inspect_format != "json")
                throw std::runtime_error(tr_fmt("cli.err.invalid_value", config.inspect_format));
            // kind 规范化（Global Constraint c）
            std::string kind;
            {
                std::string k = config.inspect_kind;
                for (auto& c : k) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (k == "equip" || k == "equipments" || k == "equipment") kind = "equip";
                else if (k == "ench" || k == "enchantments" || k == "enchantment") kind = "ench";
                else if (k == "tags") kind = "tags";
                else throw std::runtime_error(tr_fmt("cli.err.invalid_inspect_kind", config.inspect_kind));
            }
            _ctx.load_profiles();
            if (!_ctx.profile_exists(config.profile_target))
                throw std::runtime_error(tr_fmt("cli.err.profile_not_found", config.profile_target));
            // --effective：数据源 = 依赖合并有效视图（solve 消费同一视图，
            // BesqContext::effective_profile）；缺省 = 自身数据（行为零改动）。
            // 未知 profile 已由上方 profile_exists 预校验报同一本地化错误；
            // 依赖环异常由 main 顶层 catch 转干净错误退出（非本地化）。
            const Profile& p = config.inspect_effective
                ? _ctx.effective_profile(config.profile_target)
                : _ctx.profile(config.profile_target);
            // ── 收集行（filter → fields → 分页；count = 过滤后分页前）──
            // 列定义保持全列（headers/numeric/bool_cols 永不收缩为字段子集）；
            // --fields 只在行循环前算一次全列下标子集 selected，逐行按全列下标取
            // cell——修复 review C1：原按行重算子集并把 headers/numeric 收缩，
            // 第 2 行起 i 用子集位置索引全列 → 错位，json 模式对名字 stoll 崩溃。
            std::vector<std::string> headers;
            std::vector<bool> numeric;      // 全列：int 列标记（json 输出 stoll）
            std::vector<bool> bool_cols;    // 全列：bool 列标记（json 输出 Json(bool)）
            std::vector<size_t> selected;   // --fields 选中的全列下标（空 = 全列）
            std::vector<std::vector<std::string>> rows;
            auto contains = [](const std::string& hay, const std::string& needle) {
                if (needle.empty()) return true;
                auto h = hay; auto n = needle;
                for (auto& c : h) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                for (auto& c : n) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                return h.find(n) != std::string::npos;
            };
            auto compute_selected = [&]() {
                // fields 空 → 全列；否则按逗号选择（未知列报错）。仅行循环前调用一次。
                // 重复列名（如 `--fields id,id`）去重，保留首次出现（review：重复列
                // 会让 json 行键重复覆盖、text 出现两个同名表头）。
                if (config.inspect_fields.empty()) {
                    for (size_t i = 0; i < headers.size(); ++i) selected.push_back(i);
                    return;
                }
                for (const auto& f : string_utils::split(config.inspect_fields, ',')) {
                    const std::string name = string_utils::trim(f);
                    const auto it = std::find(headers.begin(), headers.end(), name);
                    if (it == headers.end())
                        throw std::runtime_error(tr_fmt("cli.err.invalid_inspect_field", name,
                            string_utils::join(headers, ", ")));
                    const size_t idx = static_cast<size_t>(it - headers.begin());
                    if (std::find(selected.begin(), selected.end(), idx) == selected.end())
                        selected.push_back(idx);
                }
            };
            auto pick = [&](const std::vector<std::string>& all) {
                std::vector<std::string> cells;
                cells.reserve(selected.size());
                for (const size_t idx : selected) cells.push_back(all[idx]);
                return cells;
            };
            auto str = [](const NSID& id) { return id.str(); };
            if (kind == "ench") {
                headers = {"id", "name", "max_level", "limited_level", "multiplier", "is_treasure"};
                numeric = {false, false, true, true, true, false};
                bool_cols = {false, false, false, false, false, true};
                compute_selected();
                for (const auto& e : p.ench()) {
                    if (!contains(e.id.str(), config.inspect_filter)
                        && !contains(e.name, config.inspect_filter)) continue;
                    std::vector<std::string> all = {str(e.id), e.name,
                        std::to_string(e.max_level), std::to_string(e.limited_level),
                        std::to_string(e.multiplier), e.is_treasure ? "true" : "false"};
                    rows.push_back(pick(all));
                }
            } else if (kind == "equip") {
                headers = {"id", "name", "category", "max_durability"};
                numeric = {false, false, false, true};
                bool_cols = {false, false, false, false};
                compute_selected();
                for (const auto& e : p.eq()) {
                    if (!contains(e.id.str(), config.inspect_filter)
                        && !contains(e.name, config.inspect_filter)) continue;
                    std::vector<std::string> all = {str(e.id), e.name, str(e.category),
                        std::to_string(e.max_durability)};
                    rows.push_back(pick(all));
                }
            } else {
                headers = {"id", "name"};
                numeric = {false, false};
                bool_cols = {false, false};
                compute_selected();
                for (const auto& t : p.tags()) {
                    if (!contains(t.id.str(), config.inspect_filter)) continue;
                    std::vector<std::string> all = {str(t.id), t.name};
                    rows.push_back(pick(all));
                }
            }
            const size_t total = rows.size();
            // --limit 负值非法（分页前校验；`--limit=-1` 绑定 -1 走到这里，
            // `--limit -1` 空格形态在解析层即 missing_value）
            if (config.inspect_limit < 0)
                throw std::runtime_error(tr_fmt("cli.err.invalid_value", std::to_string(config.inspect_limit)));
            if (config.inspect_limit > 0) {
                const size_t page = config.inspect_page > 0 ? static_cast<size_t>(config.inspect_page) : 1;
                const size_t start = (page - 1) * static_cast<size_t>(config.inspect_limit);
                std::vector<std::vector<std::string>> page_rows;
                for (size_t i = start; i < rows.size() && page_rows.size() < static_cast<size_t>(config.inspect_limit); ++i)
                    page_rows.push_back(std::move(rows[i]));
                rows = std::move(page_rows);
            }
            if (config.inspect_format == "json") {
                Json o = Json::object();
                o["kind"] = Json(kind);
                o["count"] = Json(static_cast<int64_t>(total));
                Json arr = Json::array();
                for (const auto& row : rows) {
                    Json r = Json::object();
                    // row 按 selected 排列；类型取全列标记（numeric → int、bool_cols → bool）
                    for (size_t k = 0; k < selected.size() && k < row.size(); ++k) {
                        const size_t idx = selected[k];
                        if (numeric[idx])
                            r[headers[idx]] = Json(static_cast<int64_t>(std::stoll(row[k])));
                        else if (bool_cols[idx])
                            r[headers[idx]] = Json(row[k] == "true");
                        else
                            r[headers[idx]] = Json(row[k]);
                    }
                    arr.push_back(std::move(r));
                }
                o["rows"] = std::move(arr);
                std::cout << o.to_string() << "\n";
            } else {
                // text：按 selected 构建子集表头/数值标记（全列标记永不收缩）
                std::vector<std::string> out_headers;
                std::vector<bool> out_numeric;
                out_headers.reserve(selected.size());
                out_numeric.reserve(selected.size());
                for (const size_t idx : selected) {
                    out_headers.push_back(headers[idx]);
                    out_numeric.push_back(numeric[idx]);
                }
                std::cout << tr_fmt("cli.msg.inspect_count", rows.size(), total) << "\n";
                print_aligned_table(out_headers, rows, out_numeric);
            }
            flush_output();
            return 0;
        }
        case Config::ProfileAction::sql: {
            // -i 与 <stmt> 互斥（替代片 3 的 REPL 占位错误）
            if (config.sql_interactive && !config.sql_stmt.empty())
                throw std::runtime_error(tr("cli.err.sql_repl_exclusive"));
            // -i：交互式 REPL（行驱动/多行续行/HELP·QUIT/错误不退出/常驻会话）
            if (config.sql_interactive)
                return run_sql_repl(config);
            // 无 stmt + 无 -i：打印简短用法（exit 0）
            if (config.sql_stmt.empty()) {
                std::cout << "profile sql -i\n";
                std::cout << "profile sql \"<stmt>\"\n";
                flush_output();
                return 0;
            }
            if (config.sql_format != "text" && config.sql_format != "json")
                throw std::runtime_error(tr_fmt("cli.err.invalid_value", config.sql_format));
            _ctx.load_profiles();
            // 工作 profile：--profile 显式 > ctx 当前激活；未知 → 预校验干净报错
            // （SqlSession::use() 对未知 profile 抛裸 runtime_error，此处先挡）
            const std::string prof = config.sql_profile.empty() ? _ctx.active_profile() : config.sql_profile;
            if (!_ctx.profile_exists(prof))
                throw std::runtime_error(tr_fmt("cli.err.profile_not_found", prof));

            std::string error;
            auto result = _ctx.run_sql(config.sql_stmt, prof, error);
            if (!error.empty()) {
                // 链中止但先前语句已写入（脏）：先给未保存警告（stderr），再抛错误
                // （exit 1）——否则已应用的内存变更在错误后无声消失。
                if (!result.dirty.empty())
                    std::cerr << tr_fmt("cli.msg.sql_unsaved",
                                        string_utils::join(result.dirty, ", ")) << std::endl;
                throw std::runtime_error(error);
            }

            // 逐条消息 + 最后一条结果渲染（抽取的共享辅助；行为逐字节不变——
            // chain json 对写语句保持 `[[]]` 输出，GC6 回归门）
            print_sql_messages(result.steps, config.sql_format, /*errors_to_stderr=*/false);
            print_sql_result(result.last, config.sql_format);
            flush_output();
            // 脏退出警告（stderr，exit 0）：任一语句写过且未 SAVE
            if (!result.dirty.empty())
                std::cerr << tr_fmt("cli.msg.sql_unsaved",
                                    string_utils::join(result.dirty, ", ")) << std::endl;
            return 0;
        }
        default:
            // 无动作（如 `besq profile` 裸命令）不再静默成功——按解析失败处理
            throw std::runtime_error(tr("cli.err.parse_failed"));
    }
}

// ============================================================================
// profile sql 渲染共享辅助（stmt 分支 inline 逻辑抽取，行为逐字节不变）
// ============================================================================

void CLIApp::print_sql_messages(std::span<const business::sql::SqlResult> steps,
                                const std::string& format, bool errors_to_stderr) {
    for (const auto& step : steps) {
        if (step.message.empty())
            continue;
        std::string msg = step.message;
        // SAVE 成功消息（"saved: a, b"）本地化；STATUS 摘要等保持原文
        if (msg.starts_with("saved: "))
            msg = tr_fmt("cli.msg.sql_saved", msg.substr(7));
        // REPL（errors_to_stderr）：语句错误始终走 stderr（交互下错误更清晰）；
        // 非交互 stmt 分支：text → stdout，json → stderr（stdout 保持纯 JSON）
        if (format == "json" || (errors_to_stderr && _ctx.sql_message_is_error(step.message)))
            std::cerr << msg << "\n";
        else
            std::cout << msg << "\n";
    }
}

void CLIApp::print_sql_result(const business::sql::SqlResult& r, const std::string& format, bool suppress_empty_json) {
    if (format == "json") {
        // REPL json 抑制（片 3 N2）：写语句/无结果（headers 空）时跳过输出——
        // 交互下 `[[]]` 是噪音，抑制后 stdout 保持纯 JSON 且写语句零输出。
        // chain 路径（suppress=false）保持逐字节 `[[]]`（GC6 回归门）。
        if (suppress_empty_json && r.headers.empty())
            return;
        // json → 数组（[表头, 行...]）
        Json arr = Json::array();
        Json headers = Json::array();
        for (const auto& h : r.headers)
            headers.push_back(Json(h));
        arr.push_back(std::move(headers));
        for (const auto& row : r.rows) {
            Json rr = Json::array();
            for (const auto& cell : row)
                rr.push_back(Json(cell));
            arr.push_back(std::move(rr));
        }
        std::cout << arr.to_string() << "\n";
        return;
    }
    if (r.headers.empty())
        return;
    // text → 对齐表格；数值列启发：列内全部单元格为整数字符串 → 右对齐
    auto is_int_str = [](const std::string& s) {
        if (s.empty())
            return false;
        size_t i = (s[0] == '-' || s[0] == '+') ? 1 : 0;
        if (i >= s.size())
            return false;
        for (; i < s.size(); ++i)
            if (!std::isdigit(static_cast<unsigned char>(s[i])))
                return false;
        return true;
    };
    std::vector<bool> numeric(r.headers.size(), false);
    for (size_t c = 0; c < r.headers.size(); ++c) {
        bool all_int = !r.rows.empty();
        for (const auto& row : r.rows) {
            if (c >= row.size() || !is_int_str(row[c])) { all_int = false; break; }
        }
        numeric[c] = all_int;
    }
    print_aligned_table(r.headers, r.rows, numeric);
}

// ============================================================================
// run_sql_repl — profile sql -i 交互式 REPL 循环（片 3）
// ============================================================================
// 行驱动规则（plan 全局约束 5）：
//   - 读行 trim；空行跳过；`quit`/`help`（trim + 去尾部 ';' + 大小写不敏感）拦截；
//   - 其余行追加到累积缓冲 B（保留换行）；
//   - 提交判定：B trim 后以 ';' 结尾 → 提交；否则 parse(B) —— 成功 → 提交（分号
//     可省略）；error 含 "expected" → 续行（...> 提示）；否则硬错误（stderr，清 B）；
//   - 提交 = parse(B) → 逐条 session.execute（失败停止该批，错误不退出）→ 渲染；
//   - UNDO 不是语句（parser 报 unsupported）：trim + 去尾部 ';' 后大小写不敏感
//     恰为 "undo" → 直接 session.undo；
//   - EOF：B 非空 → 同提交语义执行；QUIT/EOF → 脏警告（stderr）→ return 0。
// 交互 UI（提示符/HELP/undo 确认）text → stdout；json → stderr（stdout 纯 JSON）。

int CLIApp::run_sql_repl(const Config& config) {
    if (config.sql_format != "text" && config.sql_format != "json")
        throw std::runtime_error(tr_fmt("cli.err.invalid_value", config.sql_format));
    _ctx.load_profiles();
    // 工作 profile：--profile 显式 > ctx 当前激活；未知 → 预校验干净报错
    const std::string prof = config.sql_profile.empty() ? _ctx.active_profile() : config.sql_profile;
    if (!_ctx.profile_exists(prof))
        throw std::runtime_error(tr_fmt("cli.err.profile_not_found", prof));
    auto sess = _ctx.create_sql_session(prof);

    std::string buffer;   // 累积缓冲 B（保留换行）

    // 交互 UI 输出：text → stdout；json → stderr（stdout 保持纯 JSON 机器输出）
    auto ui_out = [&]() -> std::ostream& {
        return config.sql_format == "json" ? std::cerr : std::cout;
    };
    // "undo" 命令判定：trim + 去尾部 ';' + 大小写不敏感
    auto is_undo = [](const std::string& t) {
        std::string s = t;
        while (!s.empty() && s.back() == ';')
            s.pop_back();
        s = string_utils::trim(s);
        return string_utils::to_lower(s) == "undo";
    };
    // UNDO 分发：成功 → `undo: reverted`；失败 → err（stderr）
    auto do_undo = [&]() {
        std::string err;
        if (sess->undo(err))
            ui_out() << "undo: reverted\n";
        else
            std::cerr << (err.empty() ? "undo: nothing to undo" : err) << "\n";
    };
    // 解析 + 逐条执行（失败停止该批，与链式一致）+ 渲染（不修改 buffer）
    auto run_batch = [&](const std::string& src) {
        business::sql::SqlParser parser;
        std::vector<business::sql::SqlStmt> stmts = parser.parse(src);
        if (!parser.error.empty()) {
            std::cerr << parser.error << "\n";   // 提交时解析失败 → 硬错误（stderr）
            return;
        }
        std::vector<business::sql::SqlResult> batch;
        business::sql::SqlResult last;
        for (const auto& stmt : stmts) {
            business::sql::SqlResult r;
            try {
                r = sess->execute(stmt);
            } catch (const std::exception& e) {
                r.message = e.what();
            }
            batch.push_back(r);
            last = r;
            if (_ctx.sql_message_is_error(r.message))
                break;   // 语句失败 → 停止该批（错误不退出 REPL）
        }
        print_sql_messages(batch, config.sql_format, /*errors_to_stderr=*/true);
        // REPL 抑制空结果 json（`[[]]`）——chain 路径不传（GC6 逐字节约束）。
        print_sql_result(last, config.sql_format, /*suppress_empty_json=*/true);
    };
    // 提交累积缓冲 B（两调用点已前置过滤 UNDO，这里只跑批；EOF 路径不走本函数）
    auto submit_buffer = [&]() {
        run_batch(buffer);
        buffer.clear();
    };

    while (true) {
        ui_out() << (buffer.empty() ? "profile> " : "...> ") << std::flush;
        std::string line;
        if (!std::getline(std::cin, line))
            break;   // EOF
        const std::string tline = string_utils::trim(line);
        if (tline.empty())
            continue;
        // QUIT / HELP：trim + 去尾部 ';' + 大小写不敏感
        std::string cmd = tline;
        while (!cmd.empty() && cmd.back() == ';')
            cmd.pop_back();
        cmd = string_utils::trim(cmd);
        const std::string ccmd = string_utils::to_lower(cmd);
        if (ccmd == "quit")
            break;
        if (ccmd == "help") {
            ui_out() << tr("cli.help.sql_repl") << "\n";
            continue;
        }
        // 其余行 → 追加到 B
        buffer += line;
        buffer += "\n";

        // 提交判定
        const std::string tb = string_utils::trim(buffer);
        if (is_undo(tb)) {                     // is_undo 剥尾部 ';'：`undo` 与 `undo;` 都在此捕获
            do_undo();
            buffer.clear();
            continue;
        }
        if (!tb.empty() && tb.back() == ';') { // (a) 分号提交
            submit_buffer();
            continue;
        }
        business::sql::SqlParser parser;       // (b) 省略分号判定
        parser.parse(buffer);
        if (parser.error.empty()) {
            submit_buffer();
            continue;
        }
        if (parser.error.starts_with("expected"))
            continue;                          // 续行（下一轮 ...> 提示，B 保留）
        std::cerr << parser.error << "\n";     // 硬错误（stderr，清 B）
        buffer.clear();
    }

    // EOF/QUIT 残余缓冲：非空 → 同提交语义（UNDO / 解析执行）
    if (!string_utils::trim(buffer).empty()) {
        if (is_undo(string_utils::trim(buffer)))
            do_undo();
        else
            run_batch(buffer);
    }

    // 退出脏警告（stderr，exit 0；REPL 不自动 SAVE）
    const auto dirty = sess->dirty_profiles();
    if (!dirty.empty())
        std::cerr << tr_fmt("cli.msg.sql_unsaved", string_utils::join(dirty, ", ")) << "\n";
    flush_output();
    return 0;
}

int CLIApp::run_algo(const Config& config) {
    switch (config.algo_action) {
        case Config::AlgoAction::list: {
            const std::string algo_dir = AppConfig::get().algo_dir;
            if (std::filesystem::is_directory(algo_dir))
                _ctx.load_algorithms(algo_dir);
            auto algos = _ctx.list_algorithms();
            std::cout << tr_fmt("cli.msg.list_algorithms", algos.size()) << "\n";
            for (const auto& name : algos)
                std::cout << "  " << name << "\n";
            flush_output();
            return 0;
        }
        case Config::AlgoAction::set_dir: {
            if (config.algo_target.empty())
                throw std::runtime_error(tr("cli.err.empty_dir"));
            AppConfig::get().algo_dir = config.algo_target;
            persist_dir_settings(false, config.algo_target);
            std::cout << tr_fmt("cli.msg.dir_set", config.algo_target) << "\n";
            flush_output();
            return 0;
        }
        case Config::AlgoAction::inspect: {
            if (config.inspect_format != "text" && config.inspect_format != "json")
                throw std::runtime_error(tr_fmt("cli.err.invalid_value", config.inspect_format));
            const std::string algo_dir = AppConfig::get().algo_dir;
            if (std::filesystem::is_directory(algo_dir))
                _ctx.load_algorithms(algo_dir);
            AlgorithmDetail d;
            try {
                d = _ctx.algorithm_detail(config.algo_target);
            } catch (const std::exception&) {
                auto algos = _ctx.list_algorithms();
                // 目标确实在算法列表中 → 算法存在但 detail 查询失败（插件损坏/
                // 元数据异常）：保留原始异常，不误报 unknown_algo。
                if (std::find(algos.begin(), algos.end(), config.algo_target) != algos.end())
                    throw;
                throw std::runtime_error(tr_fmt("pipeline.err.unknown_algo",
                    config.algo_target, string_utils::join(algos, ", ")));
            }
            if (config.inspect_format == "json") {
                Json o = Json::object();
                o["name"] = Json(d.name);
                o["version"] = Json(d.version);
                o["origin"] = Json(d.origin == AlgorithmOrigin::builtin ? "builtin" : "plugin");
                if (!d.plugin_path.empty()) o["plugin_path"] = Json(d.plugin_path);
                o["is_resumable"] = Json(d.is_resumable);
                o["supported_mode"] = Json(d.supported_mode);
                o["has_audit"] = Json(d.has_audit);
                if (d.predicted_sec.has_value()) o["predicted_sec"] = Json(*d.predicted_sec);
                std::cout << o.to_string() << "\n";
            } else {
                std::cout << "name: " << d.name << "\n";
                std::cout << "version: " << d.version << "\n";
                std::cout << "origin: " << (d.origin == AlgorithmOrigin::builtin ? "builtin" : "plugin") << "\n";
                if (!d.plugin_path.empty()) std::cout << "plugin_path: " << d.plugin_path << "\n";
                std::cout << "is_resumable: " << (d.is_resumable ? "true" : "false") << "\n";
                std::cout << "supported_mode: " << d.supported_mode << "\n";
                std::cout << "has_audit: " << (d.has_audit ? "true" : "false") << "\n";
                if (d.predicted_sec.has_value())
                    std::cout << "predicted_sec: " << *d.predicted_sec << "\n";
            }
            flush_output();
            return 0;
        }
        default:
            // 无动作（如 `besq algo` 裸命令）不再静默成功——按解析失败处理
            throw std::runtime_error(tr("cli.err.parse_failed"));
    }
}

// ============================================================================
// Parser options table (hidden from header)
// ============================================================================

namespace {
using namespace cli;

/// True when the user literally passed `--profile` (either `--profile X` or
/// `--profile=X`).  `config.profile` alone cannot tell: CLIParser applies the
/// default_v ("builtin:vanilla") during parse(), so an omitted --profile is
/// value-identical to an explicit `--profile builtin:vanilla`.  The token
/// scan runs before any `--` terminator (everything after `--` is positional).
bool has_profile_token(int argc, char* argv[]) {
    for (int i = 1; i < argc; ++i) {
        std::string_view a(argv[i]);
        if (a == "--")
            break;
        if (a == "--profile" || a.starts_with("--profile="))
            return true;
    }
    return false;
}

// ── serve 表 ──
const auto SERVE_OPTS = OptionTable{
    Flag{.long_name = "help",    .short_name = 'h', .help_key = "cli.help.help_desc",    .help_group = "cli.help.group_info"},
    Flag{.long_name = "verbose", .short_name = 'v', .help_key = "cli.help.verbose_desc", .help_group = "cli.help.group_output"},
    Flag{.long_name = "version", .short_name = 'V', .help_key = "cli.help.version_desc", .help_group = "cli.help.group_info"},
    Option<std::string>{.long_name = "host",    .help_key = "cli.help.host_desc",    .help_group = "cli.help.group_platform"},
    Option<unsigned int>{.long_name = "port",    .help_key = "cli.help.port_desc",    .help_group = "cli.help.group_platform", .default_v = 0u},
    Option<unsigned int>{.long_name = "workers", .help_key = "cli.help.workers_desc", .help_group = "cli.help.group_platform"},
    Option<std::string>{.long_name = "res-dir", .help_key = "cli.help.res_dir_desc", .help_group = "cli.help.group_platform"},
};

// ── algo 表 ──
const auto ALGO_OPTS = OptionTable{
    Flag{.long_name = "help",    .short_name = 'h', .help_key = "cli.help.help_desc",    .help_group = "cli.help.group_info"},
    Flag{.long_name = "verbose", .short_name = 'v', .help_key = "cli.help.verbose_desc", .help_group = "cli.help.group_output"},
    Flag{.long_name = "version", .short_name = 'V', .help_key = "cli.help.version_desc", .help_group = "cli.help.group_info"},
    Command<>{.name = "list", .help_key = "cli.cmd.list_desc"},
    Command<Positional<std::string>>{.name = "set_dir", .help_key = "cli.cmd.set_dir_desc",
        .table = OptionTable{Positional<std::string>{.name = "dir", .help_key = "cli.help.dir_desc"}}},
    Command<Positional<std::string>, Option<std::string>>{
        .name = "inspect", .help_key = "cli.cmd.algo_inspect_desc",
        .table = OptionTable{
            Positional<std::string>{.name = "algo", .help_key = "cli.help.algorithm_desc"},
            Option<std::string>{.long_name = "format", .help_key = "cli.help.inspect_format_desc", .default_v = std::string("text")},
        }},
};

// ── profile 表 ──
const auto PROFILE_OPTS = OptionTable{
    Flag{.long_name = "help",    .short_name = 'h', .help_key = "cli.help.help_desc",    .help_group = "cli.help.group_info"},
    Flag{.long_name = "verbose", .short_name = 'v', .help_key = "cli.help.verbose_desc", .help_group = "cli.help.group_output"},
    Flag{.long_name = "version", .short_name = 'V', .help_key = "cli.help.version_desc", .help_group = "cli.help.group_info"},
    Command<>{.name = "list", .help_key = "cli.cmd.list_desc"},
    Command<Positional<std::string>>{.name = "set_dir", .help_key = "cli.cmd.set_dir_desc",
        .table = OptionTable{Positional<std::string>{.name = "dir", .help_key = "cli.help.dir_desc"}}},
    Command<Positional<std::string>>{.name = "import", .help_key = "cli.cmd.import_desc",
        .table = OptionTable{Positional<std::string>{.name = "file", .help_key = "cli.help.file_desc"}}},
    Command<Option<std::string>, Option<std::string>, Option<std::string>>{
        .name = "export", .help_key = "cli.cmd.export_desc",
        .table = OptionTable{
            Option<std::string>{.long_name = "profile", .help_key = "cli.help.profile_desc"},
            Option<std::string>{.long_name = "file",    .help_key = "cli.help.file_desc"},
            Option<std::string>{.long_name = "format",  .help_key = "cli.help.export_format_desc", .default_v = std::string("json")},
        }},
    Command<Positional<std::string>>{.name = "info", .help_key = "cli.cmd.info_desc",
        .table = OptionTable{Positional<std::string>{.name = "profile", .help_key = "cli.help.profile_desc"}}},
    Command<Positional<std::string>, Option<std::string>, Option<std::string>>{
        .name = "publish", .help_key = "cli.cmd.publish_desc",
        .table = OptionTable{
            Positional<std::string>{.name = "profile", .help_key = "cli.help.profile_desc"},
            Option<std::string>{.long_name = "version", .help_key = "cli.help.publish_version_desc"},
            Option<std::string>{.long_name = "tag",     .help_key = "cli.help.publish_tag_desc"},
        }},
    Command<Positional<std::string>, Positional<std::string>,
            Option<std::string>, Option<std::string>, Option<int>, Option<int>, Option<std::string>, Flag>{
        .name = "inspect", .help_key = "cli.cmd.inspect_desc",
        .table = OptionTable{
            Positional<std::string>{.name = "profile", .help_key = "cli.help.profile_desc"},
            Positional<std::string>{.name = "kind",    .help_key = "cli.cmd.inspect_kind_desc"},
            Option<std::string>{.long_name = "filter", .help_key = "cli.help.filter_desc"},
            Option<std::string>{.long_name = "fields", .help_key = "cli.help.fields_desc"},
            Option<int>{.long_name = "limit", .help_key = "cli.help.limit_desc", .default_v = 0},
            Option<int>{.long_name = "page",  .help_key = "cli.help.page_desc",  .default_v = 1},
            Option<std::string>{.long_name = "format", .help_key = "cli.help.inspect_format_desc", .default_v = std::string("text")},
            Flag{.long_name = "effective", .help_key = "cli.help.effective_desc"},
        }},
    Command<Positional<std::string>, Option<std::string>, Flag, Option<std::string>>{
        .name = "sql", .help_key = "cli.cmd.sql_desc",
        .table = OptionTable{
            Positional<std::string>{.name = "stmt", .help_key = "cli.help.sql_stmt_desc"},
            Option<std::string>{.long_name = "profile", .help_key = "cli.help.sql_profile_desc"},
            Flag{.long_name = "interactive", .short_name = 'i', .help_key = "cli.help.sql_interactive_desc"},
            Option<std::string>{.long_name = "format", .help_key = "cli.help.sql_format_desc", .default_v = std::string("text")},
        }},
};

// ── solve 命令表 = 顶层表的前 20 项（全局三项 + list-langs + lang + 16 solve 选项）──
const auto SOLVE_CMD_OPTS = OptionTable{
    Flag{.long_name = "help",    .short_name = 'h', .help_key = "cli.help.help_desc",    .help_group = "cli.help.group_info"},
    Flag{.long_name = "verbose", .short_name = 'v', .help_key = "cli.help.verbose_desc", .help_group = "cli.help.group_output"},
    Flag{.long_name = "version", .short_name = 'V', .help_key = "cli.help.version_desc", .help_group = "cli.help.group_info"},
    Flag{.long_name = "list-langs", .help_key = "cli.help.list_langs_desc", .help_group = "cli.help.group_info"},
    Option<std::string>{.long_name = "lang", .help_key = "cli.help.lang_desc", .help_group = "cli.help.group_info"},
    Option<std::string>{.long_name = "algorithm", .alt_long = "algo", .help_key = "cli.help.algorithm_desc", .help_group = "cli.help.group_basic"},
    Option<std::string>{.long_name = "target", .short_name = 't', .help_key = "cli.help.target_desc", .help_group = "cli.help.group_basic"},
    Option<std::string>{.long_name = "source", .short_name = 's', .help_key = "cli.help.source_desc", .help_group = "cli.help.group_basic"},
    Option<std::string>{.long_name = "platform", .alt_long = "mce", .help_key = "cli.help.platform_desc", .help_group = "cli.help.group_platform", .default_v = std::string("auto")},
    Option<std::string>{.long_name = "format", .short_name = 'f', .help_key = "cli.help.format_desc", .help_group = "cli.help.group_output", .default_v = std::string("text")},
    Option<int>{.long_name = "solutions", .short_name = 'n', .help_key = "cli.help.solutions_desc", .help_group = "cli.help.group_basic", .default_v = 1},
    Option<std::string>{.long_name = "memory", .help_key = "cli.help.memory_desc", .help_group = "cli.help.group_advanced"},
    Option<int>{.long_name = "max-time", .help_key = "cli.help.max_time_desc", .help_group = "cli.help.group_advanced"},
    Option<int>{.long_name = "max-threads", .short_name = 'j', .help_key = "cli.help.max_threads_desc", .help_group = "cli.help.group_advanced"},
    Option<std::string>{.long_name = "algo-opt", .help_key = "cli.help.algo_opt_desc", .help_group = "cli.help.group_advanced"},
    Option<std::string>{.long_name = "input", .short_name = 'i', .help_key = "cli.help.input_desc", .help_group = "cli.help.group_advanced"},
    Option<std::string>{.long_name = "output", .short_name = 'o', .help_key = "cli.help.output_desc", .help_group = "cli.help.group_output"},
    Option<std::string>{.long_name = "resume", .help_key = "cli.help.resume_desc", .help_group = "cli.help.group_advanced"},
    Option<std::string>{.long_name = "config", .short_name = 'c', .help_key = "cli.help.config_desc", .help_group = "cli.help.group_platform"},
    Option<std::string>{.long_name = "profile", .help_key = "cli.help.profile_desc", .help_group = "cli.help.group_profile", .default_v = std::string("builtin:vanilla")},
};

// ── 顶层表（= solve，默认）：SOLVE_CMD_OPTS 同布局 + 4 个命令条目 ──
const auto BESQ_OPTIONS = OptionTable{
    Flag{.long_name = "help",    .short_name = 'h', .help_key = "cli.help.help_desc",    .help_group = "cli.help.group_info"},
    Flag{.long_name = "verbose", .short_name = 'v', .help_key = "cli.help.verbose_desc", .help_group = "cli.help.group_output"},
    Flag{.long_name = "version", .short_name = 'V', .help_key = "cli.help.version_desc", .help_group = "cli.help.group_info"},
    Flag{.long_name = "list-langs", .help_key = "cli.help.list_langs_desc", .help_group = "cli.help.group_info"},
    Option<std::string>{.long_name = "lang", .help_key = "cli.help.lang_desc", .help_group = "cli.help.group_info"},
    Option<std::string>{.long_name = "algorithm", .alt_long = "algo", .help_key = "cli.help.algorithm_desc", .help_group = "cli.help.group_basic"},
    Option<std::string>{.long_name = "target", .short_name = 't', .help_key = "cli.help.target_desc", .help_group = "cli.help.group_basic"},
    Option<std::string>{.long_name = "source", .short_name = 's', .help_key = "cli.help.source_desc", .help_group = "cli.help.group_basic"},
    Option<std::string>{.long_name = "platform", .alt_long = "mce", .help_key = "cli.help.platform_desc", .help_group = "cli.help.group_platform", .default_v = std::string("auto")},
    Option<std::string>{.long_name = "format", .short_name = 'f', .help_key = "cli.help.format_desc", .help_group = "cli.help.group_output", .default_v = std::string("text")},
    Option<int>{.long_name = "solutions", .short_name = 'n', .help_key = "cli.help.solutions_desc", .help_group = "cli.help.group_basic", .default_v = 1},
    Option<std::string>{.long_name = "memory", .help_key = "cli.help.memory_desc", .help_group = "cli.help.group_advanced"},
    Option<int>{.long_name = "max-time", .help_key = "cli.help.max_time_desc", .help_group = "cli.help.group_advanced"},
    Option<int>{.long_name = "max-threads", .short_name = 'j', .help_key = "cli.help.max_threads_desc", .help_group = "cli.help.group_advanced"},
    Option<std::string>{.long_name = "algo-opt", .help_key = "cli.help.algo_opt_desc", .help_group = "cli.help.group_advanced"},
    Option<std::string>{.long_name = "input", .short_name = 'i', .help_key = "cli.help.input_desc", .help_group = "cli.help.group_advanced"},
    Option<std::string>{.long_name = "output", .short_name = 'o', .help_key = "cli.help.output_desc", .help_group = "cli.help.group_output"},
    Option<std::string>{.long_name = "resume", .help_key = "cli.help.resume_desc", .help_group = "cli.help.group_advanced"},
    Option<std::string>{.long_name = "config", .short_name = 'c', .help_key = "cli.help.config_desc", .help_group = "cli.help.group_platform"},
    Option<std::string>{.long_name = "profile", .help_key = "cli.help.profile_desc", .help_group = "cli.help.group_profile", .default_v = std::string("builtin:vanilla")},
    // ── 命令（索引 20-23）──
    Command<Flag, Flag, Flag, Flag, Option<std::string>, Option<std::string>, Option<std::string>, Option<std::string>, Option<std::string>, Option<std::string>, Option<int>, Option<std::string>, Option<int>, Option<int>, Option<std::string>, Option<std::string>, Option<std::string>, Option<std::string>, Option<std::string>, Option<std::string>>{
        .name = "solve", .alias = "calc", .help_key = "cli.cmd.solve_desc",
        .table = SOLVE_CMD_OPTS,
    },
    Command<Flag, Flag, Flag, Command<>, Command<Positional<std::string>>, Command<Positional<std::string>>, Command<Option<std::string>, Option<std::string>, Option<std::string>>, Command<Positional<std::string>>, Command<Positional<std::string>, Option<std::string>, Option<std::string>>, Command<Positional<std::string>, Positional<std::string>, Option<std::string>, Option<std::string>, Option<int>, Option<int>, Option<std::string>, Flag>, Command<Positional<std::string>, Option<std::string>, Flag, Option<std::string>>>{
        .name = "profile", .help_key = "cli.cmd.profile_desc", .table = PROFILE_OPTS,
    },
    Command<Flag, Flag, Flag, Command<>, Command<Positional<std::string>>, Command<Positional<std::string>, Option<std::string>>>{
        .name = "algo", .alias = "algorithm", .help_key = "cli.cmd.algo_desc", .table = ALGO_OPTS,
    },
    Command<Flag, Flag, Flag, Option<std::string>, Option<unsigned int>, Option<unsigned int>, Option<std::string>>{
        .name = "serve", .help_key = "cli.cmd.serve_desc", .table = SERVE_OPTS,
    },
};

// ── 编译期守卫：solve 命令表与顶层表前 20 项条目类型序列必须一致 ──
template<size_t... Is>
static constexpr bool solve_segment_matches(std::index_sequence<Is...>) {
    return (std::is_same_v<
                std::tuple_element_t<Is, decltype(SOLVE_CMD_OPTS.entries)>,
                std::tuple_element_t<Is, decltype(BESQ_OPTIONS.entries)>> && ...);
}
static_assert(solve_segment_matches(std::make_index_sequence<20>{}),
              "SOLVE_CMD_OPTS must match the first 20 entries of BESQ_OPTIONS");

} // anonymous namespace

// ============================================================================
// i18n translator — bridges cli::Diagnostic to project tr()
// ============================================================================

struct CLIApp::UserI18nTranslator {
    std::string operator()(const cli::Diagnostic& diag) const {
        using enum cli::ParseErrorCode;
        switch (diag.code) {
            case unknown_option:
                return tr_fmt("cli.err.unknown_option", diag.arg);
            case unknown_command:
                return tr_fmt("cli.err.unknown_command", diag.arg);
            case missing_value:
                return tr_fmt("cli.err.missing_value",
                              diag.option_name.value_or(std::string{}));
            case invalid_value:
                return tr_fmt("cli.err.invalid_value", diag.arg);
            case required_missing:
                return tr_fmt("cli.err.required_missing",
                              diag.option_name.value_or(std::string{}));
            case unexpected_positional:
                return tr_fmt("cli.err.unexpected_arg", diag.arg);
            case duplicate_option:
                return tr_fmt("cli.err.duplicate_option", diag.option_name.value_or(std::string{}));
            case flag_takes_no_value:
                return tr_fmt("cli.err.flag_no_value", diag.option_name.value_or(std::string{}));
            default:
                return tr("cli.err.unknown");
        }
    }

    std::string operator()(std::string_view key) const {
        // 唯一带 {0} 占位符的帮助条目：注入编译期 BESQ_MAX_SOLUTIONS
        if (key == "cli.help.solutions_desc")
            return tr_fmt(key, BESQ_MAX_SOLUTIONS);
        return tr(key);
    }
};

// ============================================================================
// Help text
// ============================================================================

std::string CLIApp::help_text(std::string_view program_name) {
    std::string r = cli::CLIParser(BESQ_OPTIONS, UserI18nTranslator{}).format_help(program_name);

    // Examples（顶层帮助专属）
    r += "\nExamples:\n";
    r += "  " + std::string(program_name) + " --target diamond_sword[sharpness=5,knockback=2]\n";
    r += "  " + std::string(program_name) + " --source \"protection=4\" --target diamond_chestplate[protection=5,unbreaking=3]\n";
    r += "  " + std::string(program_name) + " profile export --file out.json\n\n";

    // Enchantment format reference
    r += tr("cli.help.ench_format_header") + "\n";
    r += "  " + tr("cli.help.ench_format_id_level") + "\n";
    r += "  " + tr("cli.help.ench_format_nsid_level") + "\n";
    r += "  " + tr("cli.help.ench_format_colon") + "\n";

    return r;
}

std::string CLIApp::help_text(std::string_view program_name,
                              std::span<const std::string_view> command_path) {
    if (command_path.empty())
        return help_text(program_name);
    return cli::CLIParser(BESQ_OPTIONS, UserI18nTranslator{}).format_help(program_name, command_path);
}

// ============================================================================
// Main CLI argument parsing
// ============================================================================

namespace {

/// solve 域 post-bind：--memory 解析、--config/--algo-opt 形状、业务校验、门禁。
/// 顶层与 solve 命令共用（两表索引 0-19 布局一致）。
template<typename... Entries>
void post_bind_solve(CLIApp::Config& cfg, const cli::ParseResult<Entries...>& result,
                     int argc, char* argv[], const std::string& prog) {
    // --memory（支持 "auto"）——原索引 19 → 11
    {
        auto& raw_mem = std::get<11>(result.value);
        if (raw_mem.has_value()) {
            if (*raw_mem == "auto") {
                cfg.memory_mb = 0;
            } else {
                try {
                    int n = std::stoi(*raw_mem);
                    if (n <= 0) throw std::runtime_error(tr("cli.err.memory_not_positive"));
                    if (n > 1048576) throw std::runtime_error(tr("cli.err.memory_out_of_range"));
                    cfg.memory_mb = n;
                } catch (const std::runtime_error&) { throw;
                } catch (const std::exception&) {
                    throw std::runtime_error(tr_fmt("cli.err.invalid_memory", *raw_mem));
                }
            }
        }
    }
    // --config 空值检查——原索引 17 → 18
    {
        auto& raw_cfg = std::get<18>(result.value);
        if (raw_cfg.has_value() && raw_cfg->empty())
            throw std::runtime_error(tr("cli.err.empty_config"));
    }
    // --algo-opt 形状检查——原索引 27 → 14
    {
        auto& raw_opt = std::get<14>(result.value);
        if (raw_opt.has_value() && raw_opt->empty())
            throw std::runtime_error(tr("cli.err.empty_algo_opt"));
        if (!cfg.algo_opt_pairs.empty()) {
            for (const auto& pair : string_utils::split(cfg.algo_opt_pairs, ',')) {
                auto eq = pair.find('=');
                if (eq == std::string::npos || eq == 0 || eq + 1 >= pair.size())
                    throw std::runtime_error(tr_fmt("cli.err.invalid_algo_opt", pair));
            }
        }
    }
    // ── 业务校验（solve 域）──
    // mode 现在由 --source 推断（build_solve_request），此处保留防御性不变式
    //（切片 1 恒不触发；JSON 任务 schema 无 mode 字段——用户确认 invalid_mode 路径保留）。
    if (!cfg.target.empty() || cfg.input.has_value()) {
        if (cfg.mode != "direct" && cfg.mode != "inventory")
            throw std::runtime_error(tr_fmt("cli.err.invalid_mode", cfg.mode));
    }
    if (cfg.platform != "java" && cfg.platform != "bedrock" && cfg.platform != "auto")
        throw std::runtime_error(tr_fmt("cli.err.invalid_platform", cfg.platform));
    if (cfg.format != "text" && cfg.format != "compact" && cfg.format != "json")
        throw std::runtime_error(tr_fmt("cli.err.invalid_format", cfg.format));
    if (cfg.solutions < 0)
        throw std::runtime_error(tr("cli.err.solutions_not_positive"));
    if (cfg.solutions > static_cast<int>(BESQ_MAX_SOLUTIONS))
        throw std::runtime_error(tr_fmt("cli.err.solutions_out_of_range", BESQ_MAX_SOLUTIONS));
    if (cfg.max_time.has_value() && *cfg.max_time < 0)
        throw std::runtime_error(tr("cli.err.max_time_negative"));
    // --source requires --target（input 模式在 build_solve_request 报更具体错误）
    if (!cfg.source.empty() && cfg.target.empty() && !cfg.input.has_value())
        throw std::runtime_error(tr("cli.err.source_without_target"));
    // --config 对校验
    if (!cfg.config_pairs.empty()) {
        auto pairs = string_utils::split(cfg.config_pairs, ',');
        for (const auto& pair : pairs) {
            auto eq = pair.find('=');
            if (eq == std::string::npos)
                throw std::runtime_error(tr_fmt("cli.err.invalid_config_pair", pair));
            if (eq == 0)
                throw std::runtime_error(tr_fmt("cli.err.empty_config_key", pair));
            auto k = pair.substr(0, eq);
            auto v = pair.substr(eq + 1);
            if (v.empty())
                throw std::runtime_error(tr_fmt("cli.err.empty_config_value", pair));
            if (k != "ignore-penalty-cost" && k != "ignore-repair-cost")
                throw std::runtime_error(tr_fmt("cli.err.unknown_config_key", k));
            if (v != "true" && v != "false")
                throw std::runtime_error(tr_fmt("cli.err.invalid_config_value", k, v));
        }
    }
    // --resume 自包含检查（原逻辑保留）
    if (cfg.resume.has_value() && cfg.resume->empty())
        throw std::runtime_error(tr("cli.err.empty_resume"));
    if (cfg.resume.has_value() && (!cfg.target.empty() || cfg.input.has_value()))
        throw std::runtime_error(tr("cli.err.resume_conflict"));
    // ── 门禁：无 target/input/resume（且非 info 类）→ 报错或 brief usage ──
    //（export/publish/list 已迁出 solve 域，不再参与门禁；brief_usage 的 flush
    //  由 run() 出口/析构统一覆盖——flush_output 是私有静态，此处不可访问）
    if (!cfg.help && !cfg.version && !cfg.list_langs) {
        if (cfg.target.empty() && !cfg.input.has_value() && !cfg.resume.has_value()) {
            if (argc <= 1) {
                std::cout << tr_fmt("cli.help.usage", prog) << "\n";
                std::cout << tr_fmt("cli.err.try_help", prog) << "\n";
                cfg.brief_usage = true;
            } else {
                throw std::runtime_error(tr("cli.err.missing_target"));
            }
        }
    }
}

/// 展平本层 + 所有嵌套命令层的诊断。命令子表的错误（如 `profile list --lang`）
/// 只落在嵌套 ParseResult 里，顶层 diagnostics 为空——错误路径必须递归收集。
template<typename... Entries>
void collect_diagnostics(const cli::ParseResult<Entries...>& r, std::vector<cli::Diagnostic>& out) {
    out.insert(out.end(), r.diagnostics.begin(), r.diagnostics.end());
    [&]<size_t... Is>(std::index_sequence<Is...>) {
        (([&] {
            using ET = std::tuple_element_t<Is, std::tuple<Entries...>>;
            if constexpr (cli::is_command<ET>::value) {
                const auto& v = std::get<Is>(r.value);
                if (v.has_value()) collect_diagnostics(*v, out);
            }
        }()), ...);
    }(std::index_sequence_for<Entries...>{});
}

} // namespace

CLIApp::Config CLIApp::parse(int argc, char* argv[]) {
    std::string prog = argc > 0 ? argv[0] : "besq";

    auto cli_parser = cli::CLIParser(BESQ_OPTIONS, UserI18nTranslator{});
    auto result = cli_parser.parse(std::span<const char*>((const char**)argv, argc));

    // ── 分派（顶层无命令 = solve）──
    auto dispatch = [&]() -> Config {
        if (result.command_path.empty())
            return bind_solve_result(result);
        const std::string_view c0 = result.command_path.front();
        Config cfg;
        if (c0 == "solve")        cfg = bind_solve_result(*std::get<20>(result.value));
        else if (c0 == "profile") cfg = bind_profile_result(*std::get<21>(result.value));
        else if (c0 == "algo")    cfg = bind_algo_result(*std::get<22>(result.value));
        else if (c0 == "serve")   cfg = bind_serve_result(*std::get<23>(result.value));
        else                      return bind_solve_result(result);   // 不可达（命令名校验保证）
        // 命令前全局旗标转发：help/verbose/version 三旗标已复制进每张子表，顶层
        // 结果同样持有（索引 0/1/2）。仅在置位时转发——子结果自身旗标保持权威。
        const auto& top = result.value;
        if (std::get<0>(top)) cfg.help    = true;
        if (std::get<1>(top)) cfg.verbose = true;
        if (std::get<2>(top)) cfg.version = true;
        return cfg;
    };

    if (!result.ok()) {
        Config early_cfg = dispatch();
        early_cfg.command_path = result.command_path;
        if (result.help_requested_anywhere()) early_cfg.help = true;
        if (early_cfg.help)  return early_cfg;
        if (early_cfg.version) return early_cfg;
        for (auto& msg : result.all_messages())
            std::cerr << msg << std::endl;
        std::vector<cli::Diagnostic> diags;
        collect_diagnostics(result, diags);
        for (auto& d : diags) {
            switch (d.code) {
                case cli::ParseErrorCode::required_missing:
                case cli::ParseErrorCode::unknown_option:
                case cli::ParseErrorCode::invalid_value:
                case cli::ParseErrorCode::missing_value:
                case cli::ParseErrorCode::unknown_command:
                    throw std::runtime_error(tr("cli.err.parse_failed"));
                default: break;
            }
        }
    }

    Config cfg = dispatch();
    cfg.command_path = result.command_path;
    if (result.help_requested_anywhere())
        cfg.help = true;
    if (cfg.help || cfg.version)
        return cfg;

    if (cfg.cmd == Config::Cmd::serve && cfg.serve_port > 65535)
        throw std::runtime_error(tr_fmt("cli.err.invalid_value", std::to_string(cfg.serve_port)));

    if (cfg.cmd == Config::Cmd::solve) {
        // `--profile` 有 default_v，无法区分显式/缺省——token 扫描判定
        cfg.profile_explicit = has_profile_token(argc, argv);
        if (result.command_path.empty())
            post_bind_solve(cfg, result, argc, argv, prog);
        else
            post_bind_solve(cfg, *std::get<20>(result.value), argc, argv, prog);
    }
    return cfg;
}

// ============================================================================
// apply_config_pairs — parse --config value and apply to ForgeConfig
// ============================================================================

void CLIApp::apply_config_pairs(const std::string& config_pairs, algorithm::ForgeConfig& cfg) {
    if (config_pairs.empty()) return;
    auto pairs = string_utils::split(config_pairs, ',');
    for (const auto& pair : pairs) {
        auto eq = pair.find('=');
        if (eq == std::string::npos)
            throw std::runtime_error("Invalid config pair: '" + pair + "'. Expected key=value format.\n");
        std::string k = pair.substr(0, eq);
        std::string v = pair.substr(eq + 1);
        bool val = (v == "true");
        if (k == "ignore-penalty-cost")  cfg.ignore_penalty_cost = val;
        else if (k == "ignore-repair-cost")  cfg.ignore_repair_cost = val;
    }
}

// apply_algo_opts — parse --algo-opt k=v,k=v into SearchConfig.  The solver
// dimensions `minPenaltyFirst` / `capFirst` and `max_step_cost` are lifted
// into typed fields; everything else goes to SearchConfig::extra.
void CLIApp::apply_algo_opts(const std::string& algo_opts, algorithm::SearchConfig& cfg) {
    if (algo_opts.empty()) return;
    for (const auto& pair : string_utils::split(algo_opts, ',')) {
        auto eq = pair.find('=');
        if (eq == std::string::npos || eq == 0 || eq + 1 >= pair.size())
            throw std::runtime_error(tr_fmt("cli.err.invalid_algo_opt", pair));
        const auto key = pair.substr(0, eq);
        const auto value = pair.substr(eq + 1);
        if (key == "minPenaltyFirst" || key == "min-penalty-first" || key == "penalty") {
            bool on = false;
            if (!algorithm::parse_solve_bool(value, on))
                throw std::runtime_error(tr_fmt("cli.err.invalid_value", value));
            cfg.min_penalty_first = on;
        } else if (key == "capFirst" || key == "cap-first" || key == "cap") {
            bool on = false;
            if (!algorithm::parse_solve_bool(value, on))
                throw std::runtime_error(tr_fmt("cli.err.invalid_value", value));
            cfg.cap_first = on;
        } else if (key == "max_step_cost" || key == "max-step-cost") {
            try {
                size_t used = 0;
                const int v = std::stoi(value, &used);
                if (used != value.size() || v < 0)
                    throw std::invalid_argument("range");
                cfg.max_step_cost = v;
            } catch (const std::exception&) {
                throw std::runtime_error(tr_fmt("cli.err.invalid_value", value));
            }
        } else {
            cfg.extra.emplace(key, value);
        }
    }
}

// ====================================================================
// build_solve_request — assemble a SolveRequest from a parsed Config
// ====================================================================
// Shared by CLIApp::run() and the CLI tests.  This is where CLI options
// are wired into algorithm::SearchConfig (max_search_time, memory_mb, ...).

SolveRequest CLIApp::build_solve_request(const Config& config, BesqContext& ctx) {
    // ── mode 判定：--input 自包含任务 → inventory；否则 --source 值类型推断：
    //    整个值可解析为附魔列表 → direct；解析失败 → 按物品列表 → inventory。
    bool inventory = config.input.has_value();
    if (!inventory && !config.source.empty()) {
        try {
            EnchParser::parse(config.source, ctx.enchantments());
        } catch (const std::exception&) {
            inventory = true;
        }
    }

    SolveRequest request;
    request.mode = inventory ? AlgorithmMode::inventory : AlgorithmMode::direct;

    if (inventory) {
        if (config.input) {
            if (!config.source.empty())
                throw std::runtime_error(tr("cli.err.inventory_rejects_source"));
            // ── 两阶段：先结构解析（读 profile），激活 profile 后再交叉验证 ──
            std::string content = InventoryParser::read_content(*config.input);  // "-" → stdin
            auto dto = InventoryParser::parse_task(content);                     // structural (schema errors throw)
            // profile：CLI 显式 --profile 覆盖 JSON profile；否则 JSON 激活
            // （profile_explicit 由 argv token 判定，见 parse()；profile 字段本身
            //   携带 default_v="builtin:vanilla"，无法区分显式/缺省）
            if (!config.profile_explicit && !dto.profile.empty()) {
                auto members = split_profile_members(dto.profile);
                for (const auto& m : members) {
                    auto profiles = ctx.list_profiles();
                    if (std::find(profiles.begin(), profiles.end(), m) == profiles.end())
                        throw std::runtime_error(tr_fmt("cli.err.profile_not_found", m));
                }
                if (members.size() > 1)
                    ctx.activate_profile_group(std::move(members));
                else if (members.size() == 1)
                    ctx.activate_profile(members.front());
            }
            auto inv = InventoryParser::build_inventory(dto, ctx.enchantments(), ctx.equipment());

            // target：CLI --target 覆盖 JSON target；两者皆缺 → 报错
            if (!config.target.empty()) {
                request.target_item = ItemParser::parse(config.target, ctx.enchantments(), ctx.equipment());
            } else {
                request.target_item = inv.target_item;
                if (request.target_item.id.str().empty())
                    throw std::runtime_error(tr("cli.err.inventory_requires_target"));
            }
            request.payload = InventoryPayload{std::move(inv.items), std::move(inv.priorities)};
            // algorithm：CLI 显式 > JSON > 默认 bb_dp（库存模式精确搜索）
            request.algorithm = config.algorithm_explicit ? config.algorithm
                : (!inv.algorithm.empty() ? inv.algorithm : "bb_dp");
            // options 的两个独立维度 + max_step_cost（JSON 输入级）
            request.search_config.min_penalty_first = inv.min_penalty_first;
            request.search_config.cap_first = inv.cap_first;
            if (inv.max_step_cost >= 0)
                request.search_config.max_step_cost = inv.max_step_cost;
            else if (inv.max_step_cost < -1)
                throw std::runtime_error(tr_fmt("cli.err.invalid_value", inv.max_step_cost));
        } else {
            // ── --source 物品列表（逗号分隔 item 或 item[ench]）→ inventory ──
            std::vector<Item> items;
            for (const auto& seg : string_utils::split(config.source, ',')) {
                if (seg.empty()) continue;
                try {
                    items.push_back(ItemParser::parse(seg, ctx.enchantments(), ctx.equipment()));
                } catch (const std::exception&) {
                    // 混排/非法段：报两种接受形式，而非裸 ItemParser 错误
                    throw std::runtime_error(tr_fmt("cli.err.invalid_source_forms", config.source));
                }
            }
            if (items.empty())
                throw std::runtime_error(tr_fmt("cli.err.invalid_value", config.source));
            request.target_item = ItemParser::parse(config.target, ctx.enchantments(), ctx.equipment());
            request.payload = InventoryPayload{std::move(items), {}};
            // 物品列表 inventory：显式 --algorithm 优先，否则默认 bb_dp
            //（与 --input JSON 路径一致）
            request.algorithm = config.algorithm_explicit ? config.algorithm : "bb_dp";
        }
        // 防御性不变式（invalid_mode 路径保留；切片 1 恒不触发）
        if (request.mode != AlgorithmMode::direct && request.mode != AlgorithmMode::inventory)
            throw std::runtime_error(tr_fmt("cli.err.invalid_mode", "?"));
    } else {
        // ── direct 路径（原样保留）──
        request.target_item = ItemParser::parse(config.target, ctx.enchantments(), ctx.equipment());
        request.payload = DirectPayload{};
        if (!config.source.empty())
            request.payload = DirectPayload{EnchParser::parse(config.source, ctx.enchantments())};
        request.algorithm = config.algorithm;
    }

    request.forge_config.platform = (config.platform == "bedrock")
        ? MCE::Bedrock : MCE::Java;
    request.search_config.max_solutions = config.solutions;
    request.search_config.max_threads = static_cast<uint32_t>(config.max_threads);
    // --max-time: only override when explicitly provided. 0 = unlimited
    // (strategies/executor treat 0 as "no timeout"). When omitted, the
    // SearchConfig default (180s) is left untouched.
    if (config.max_time.has_value())
        request.search_config.max_search_time = std::chrono::seconds(*config.max_time);
    // --memory: forward when set; 0 lets A* fall back to its own 2048 MB.
    request.search_config.memory_mb = config.memory_mb;
    CLIApp::apply_config_pairs(config.config_pairs, request.forge_config);
    CLIApp::apply_algo_opts(config.algo_opt_pairs, request.search_config);
    return request;
}

// ====================================================================
// apply_edits — parse --edit format and dispatch
// ====================================================================

void CLIApp::apply_edits(const std::string& ops, BesqContext& ctx) {
    auto op_list = string_utils::split(ops, ';');
    for (const auto& op : op_list) {
        if (op.empty())
            continue;

        auto parts = string_utils::split(op, ',');
        if (parts.size() < 2)
            throw std::runtime_error(tr_fmt("cli.err.invalid_edit_op", op));

        auto& header = parts[0];
        auto colon   = header.find(':');
        if (colon == std::string::npos)
            throw std::runtime_error(tr_fmt("cli.err.invalid_edit_header", header));

        std::string target = header.substr(0, colon);
        std::string action = header.substr(colon + 1);
        std::string id     = parts[1];
        if (id.empty())
            throw std::runtime_error(tr_fmt("cli.err.empty_edit_id", op));

        if (action == "rm") {
            if (target == "ench") { ctx.remove_enchantment(id); continue; }
            if (target == "eq")   { ctx.remove_equipment(id);   continue; }
            throw std::runtime_error(tr_fmt("cli.err.unsupported_remove", target));
        }

        if (action == "add") {
            if (target == "cat") { ctx.add_category(id); continue; }

            // eq:add removed — an equipment added in isolation has no tag
            // membership (applicability is supported_items ∩ tags_of), so it
            // would be applicable to nothing. Equipment comes from data/profiles.

            if (target == "ench") {
                int32_t multiplier = 1, max_level = 1, limited_level = 0;
                bool is_treasure = false;
                for (size_t i = 2; i < parts.size(); ++i) {
                    auto eq_pos = parts[i].find('=');
                    if (eq_pos == std::string::npos) continue;
                    auto k = parts[i].substr(0, eq_pos);
                    auto v = parts[i].substr(eq_pos + 1);
                    try {
                        if (k == "multiplier")    multiplier = std::stoi(v);
                        if (k == "max_level")     max_level = std::stoi(v);
                        if (k == "limited_level") limited_level = std::stoi(v);
                    } catch (const std::exception&) {
                        throw std::runtime_error(tr_fmt("cli.err.invalid_numeric", k, v, op));
                    }
                    if (k == "is_treasure") is_treasure = (v == "true");
                }
                ctx.add_enchantment(EnchInfo{NSID(id), id, MCE::All, max_level, limited_level, multiplier, is_treasure, {}, {}});
                continue;
            }

            throw std::runtime_error(tr_fmt("cli.err.unknown_target", target));
        }

        if (action == "mod") {
            if (target == "ench") {
                EnchInfo patch;
                patch.max_level     = 0;
                patch.limited_level = -1;
                patch.multiplier    = 0;
                for (size_t i = 2; i < parts.size(); ++i) {
                    auto eq_pos = parts[i].find('=');
                    if (eq_pos == std::string::npos) continue;
                    auto k = parts[i].substr(0, eq_pos);
                    auto v = parts[i].substr(eq_pos + 1);
                    try {
                        if (k == "multiplier")    patch.multiplier = std::stoi(v);
                        if (k == "max_level")     patch.max_level = std::stoi(v);
                        if (k == "limited_level") patch.limited_level = std::stoi(v);
                    } catch (const std::exception&) {
                        throw std::runtime_error(tr_fmt("cli.err.invalid_numeric", k, v, op));
                    }
                }
                ctx.modify_enchantment(id, patch);
                continue;
            }

            throw std::runtime_error(tr_fmt("cli.err.unsupported_modify", target));
        }

        throw std::runtime_error(tr_fmt("cli.err.unknown_action", action));
    }
}
