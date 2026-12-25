// CHIM Injury Framework - SKSE plugin, CHIM build (the CHIM (Legacy) build is ../../SkyrimPlugin/src/main.cpp)
//
// Tracks wounds of the player and the followers: body region, wound type and severity.
// Wounds heal with game time (light and medium), with healing magic or potions (light and
// medium heal, severe ones get treated) and by sleeping (treated severe wounds).
// Wounds are stored in the save (SKSE co-save), shown on the body through RaceMenu body
// overlays when RaceMenu is installed, recorded in CHIM as plugin.chim-injury-framework.wound
// context events and mirrored to the chim-injury-framework server plugin, which describes them
// to the LLM. Everything goes through CHIM_API (chim.dll); this plugin opens no HTTP connection
// of its own. Settings are the chim-injury-framework plugin settings in CHIM; while CHIM has not
// sent them, Data/SKSE/Plugins/CHIMInjury.ini gives the defaults.
//
// No ESP/ESL is required. Needs SKSE, Address Library and CHIM. RaceMenu is optional (visuals).

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include "CHIM_API.h"

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/dist_sink.h>
#include <spdlog/sinks/ringbuffer_sink.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cctype>
#include <condition_variable>
#include <cstddef>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <windows.h>

namespace logger = SKSE::log;
using namespace std::chrono_literals;

namespace
{
    constexpr const char* kPluginVersion = "0.3.4";
    constexpr const char* kPluginId = "chim-injury-framework";                 // CHIM/Plugins/chim-injury-framework/plugin.json
    constexpr const char* kWoundEvent = "plugin.chim-injury-framework.wound";  // its event type, also used for reaction turns
    constexpr const char* kNotifyPrefix = "CHIM-injury: ";
    constexpr const char* kNio = "NiOverride";
    constexpr const char* kIni = "Data\\SKSE\\Plugins\\CHIMInjury.ini";
    constexpr const char* kSkeeIni = "Data\\SKSE\\Plugins\\skee64.ini";
    constexpr const char* kTextureRoot = "Actors\\Character\\CHIMInjury\\";
    constexpr const char* kDefaultOverlay = "actors\\character\\overlays\\default.dds";
    constexpr RE::FormID kCurrentFollowerFaction = 0x0005C84E;
    constexpr std::uint32_t kSerializationId = 'CHIJ';
    constexpr std::uint32_t kRecordWounds = 'WNDS';
    constexpr std::uint32_t kRecordPainted = 'PNTD';
    constexpr std::uint32_t kRecordVersion = 1;

    // ------------------------------------------------------------------------------------
    // Settings: INI defaults, overridden by the chim-injury-framework plugin settings in CHIM.
    // Only read and written on the game thread.
    // ------------------------------------------------------------------------------------
    struct Settings
    {
        bool enabled{true};
        bool debug{false};
        bool trackPlayer{true};
        bool trackFollowers{true};
        bool showOverlays{true};
        bool showOnPlayer{true};
        bool notifications{true};
        int notifyMinSeverity{2};
        bool logToChim{true};
        bool reactions{true};      // spoken reactions (policy and texts on the server)
        int logMinSeverity{2};
        float minDamagePct{5.0f};
        float mediumDamagePct{12.0f};
        float severeDamagePct{25.0f};
        int maxWounds{6};
        float lightHealDays{1.0f};
        float mediumHealDays{3.0f};
        float healMinAmount{15.0f};
        float minSleepHours{6.0f};
        int overlayStrength{100};
        bool animations{true};     // set state keywords for wound animation packs (CHIMInjury_Animations.esp)
        int animMinSeverity{2};
        bool animEpisodes{true};   // play the wounded animations in short episodes instead of all the time
        float animOnMin{5.0f};
        float animOnMax{10.0f};
        float animOffMin{20.0f};
        float animOffMax{25.0f};
        int logLevel{2};  // 0 error, 1 warn, 2 info, 3 debug
    };

    Settings g_settings;
    Settings g_iniSettings;  // CHIMInjury.ini values: the defaults for settings CHIM has not sent
    std::atomic<bool> g_serverReachable{false};

    // The table chim.dll sends once at kPostPostLoad; null when CHIM is not installed.
    const ChimApi::ChimApiV1* g_chim = nullptr;

    std::string Trim(std::string s)
    {
        const auto notSpace = [](unsigned char c) { return !std::isspace(c); };
        s.erase(s.begin(), std::find_if(s.begin(), s.end(), notSpace));
        s.erase(std::find_if(s.rbegin(), s.rend(), notSpace).base(), s.end());
        return s;
    }

    std::string ToLower(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }

    bool ReadBool(const char* section, const char* key, bool def)
    {
        return GetPrivateProfileIntA(section, key, def ? 1 : 0, kIni) != 0;
    }

    int ReadInt(const char* section, const char* key, int def)
    {
        return static_cast<int>(GetPrivateProfileIntA(section, key, def, kIni));
    }

    float ReadFloat(const char* section, const char* key, float def)
    {
        char buffer[64]{};
        GetPrivateProfileStringA(section, key, "", buffer, sizeof(buffer), kIni);
        try {
            const float value = buffer[0] ? std::stof(buffer) : def;
            return std::isfinite(value) ? value : def;  // "nan" or "inf" would slip through std::clamp
        } catch (...) {
            return def;
        }
    }

    void ClampSettings(Settings& s)
    {
        s.logLevel = std::clamp(s.logLevel, 0, 3);
        s.notifyMinSeverity = std::clamp(s.notifyMinSeverity, 1, 3);
        s.logMinSeverity = std::clamp(s.logMinSeverity, 1, 3);
        s.minDamagePct = std::clamp(s.minDamagePct, 0.0f, 100.0f);
        s.mediumDamagePct = std::clamp(s.mediumDamagePct, s.minDamagePct, 100.0f);
        s.severeDamagePct = std::clamp(s.severeDamagePct, s.mediumDamagePct, 100.0f);
        s.maxWounds = std::clamp(s.maxWounds, 1, 12);
        s.lightHealDays = std::clamp(s.lightHealDays, 0.05f, 60.0f);
        s.mediumHealDays = std::clamp(s.mediumHealDays, 0.05f, 60.0f);
        s.healMinAmount = std::clamp(s.healMinAmount, 0.0f, 1000.0f);
        s.minSleepHours = std::clamp(s.minSleepHours, 0.0f, 24.0f);
        s.overlayStrength = std::clamp(s.overlayStrength, 10, 100);
        s.animMinSeverity = std::clamp(s.animMinSeverity, 1, 3);
        s.animOnMin = std::clamp(s.animOnMin, 1.0f, 600.0f);
        s.animOnMax = std::clamp(s.animOnMax, s.animOnMin, 600.0f);
        s.animOffMin = std::clamp(s.animOffMin, 0.0f, 3600.0f);
        s.animOffMax = std::clamp(s.animOffMax, s.animOffMin, 3600.0f);
    }

    void LoadIniSettings()
    {
        auto& s = g_settings;
        s.enabled = ReadBool("General", "bEnabled", s.enabled);
        s.debug = ReadBool("General", "bDebug", s.debug);
        s.notifications = ReadBool("General", "bNotifications", s.notifications);
        s.logToChim = ReadBool("General", "bLogToChim", s.logToChim);
        s.reactions = ReadBool("General", "bReactions", s.reactions);
        s.logLevel = ReadInt("General", "iLogLevel", s.logLevel);
        s.trackPlayer = ReadBool("Tracking", "bTrackPlayer", s.trackPlayer);
        s.trackFollowers = ReadBool("Tracking", "bTrackFollowers", s.trackFollowers);
        s.showOverlays = ReadBool("Visuals", "bShowOverlays", s.showOverlays);
        s.showOnPlayer = ReadBool("Visuals", "bShowOnPlayer", s.showOnPlayer);
        s.overlayStrength = ReadInt("Visuals", "iOverlayStrength", s.overlayStrength);
        s.animations = ReadBool("Visuals", "bAnimations", s.animations);
        s.animMinSeverity = ReadInt("Visuals", "iAnimMinSeverity", s.animMinSeverity);
        s.animEpisodes = ReadBool("Visuals", "bAnimEpisodes", s.animEpisodes);
        s.animOnMin = ReadFloat("Visuals", "fAnimOnMinSeconds", s.animOnMin);
        s.animOnMax = ReadFloat("Visuals", "fAnimOnMaxSeconds", s.animOnMax);
        s.animOffMin = ReadFloat("Visuals", "fAnimOffMinSeconds", s.animOffMin);
        s.animOffMax = ReadFloat("Visuals", "fAnimOffMaxSeconds", s.animOffMax);
        s.minDamagePct = ReadFloat("Wounds", "fMinDamagePercent", s.minDamagePct);
        s.mediumDamagePct = ReadFloat("Wounds", "fMediumDamagePercent", s.mediumDamagePct);
        s.severeDamagePct = ReadFloat("Wounds", "fSevereDamagePercent", s.severeDamagePct);
        s.maxWounds = ReadInt("Wounds", "iMaxWounds", s.maxWounds);
        s.lightHealDays = ReadFloat("Healing", "fLightHealDays", s.lightHealDays);
        s.mediumHealDays = ReadFloat("Healing", "fMediumHealDays", s.mediumHealDays);
        s.healMinAmount = ReadFloat("Healing", "fHealMinAmount", s.healMinAmount);
        s.minSleepHours = ReadFloat("Healing", "fMinSleepHours", s.minSleepHours);
        ClampSettings(s);
        g_iniSettings = s;
    }

    // ------------------------------------------------------------------------------------
    // Logging: Documents/My Games/Skyrim Special Edition/SKSE/chim-injury.log, plus an in-memory
    // tail that is sent to the server for the diagnostics page.
    // ------------------------------------------------------------------------------------
    std::shared_ptr<spdlog::sinks::ringbuffer_sink_mt> g_logTail;
    std::mutex g_logSentMutex;
    std::set<std::string> g_logSent;

    void SetupLog()
    {
        auto dist = std::make_shared<spdlog::sinks::dist_sink_mt>();
        if (auto dir = logger::log_directory()) {
            dist->add_sink(std::make_shared<spdlog::sinks::basic_file_sink_mt>((*dir / "chim-injury.log").string(), true));
        }
        g_logTail = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(300);
        dist->add_sink(g_logTail);
        auto log = std::make_shared<spdlog::logger>("global log", std::move(dist));
        log->set_level(spdlog::level::info);
        log->flush_on(spdlog::level::info);
        spdlog::set_default_logger(std::move(log));
        spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] %v");
    }

    void ApplyLogLevel()
    {
        static constexpr spdlog::level::level_enum levels[] = {
            spdlog::level::err, spdlog::level::warn, spdlog::level::info, spdlog::level::debug
        };
        const auto level = g_settings.debug ? spdlog::level::debug : levels[g_settings.logLevel];
        spdlog::set_level(level);
        spdlog::flush_on(level);
    }

    // On-screen notification (where the HUD shows them). `always` ignores debug mode.
    void Notify(const std::string& text, bool always = false)
    {
        auto show = [text, always]() {
            if (always || g_settings.debug) {
                // Same game function the older CommonLib called DebugNotification (id 52050 / 52933).
                RE::SendHUDMessage::ShowHUDMessage((std::string(kNotifyPrefix) + text).c_str());
            }
        };
        if (auto tasks = SKSE::GetTaskInterface()) {
            tasks->AddTask(show);
        }
    }

    void RunOnGameThread(std::function<void()> fn)
    {
        if (auto tasks = SKSE::GetTaskInterface()) {
            tasks->AddTask([fn = std::move(fn)]() {
                try {
                    fn();
                } catch (const std::exception& e) {
                    logger::error("Game thread task failed: {}", e.what());
                }
            });
        }
    }

    // ------------------------------------------------------------------------------------
    // Tiny scheduler: runs callbacks on the game thread after a delay.
    // ------------------------------------------------------------------------------------
    class Scheduler
    {
    public:
        static Scheduler& Get()
        {
            static Scheduler instance;
            return instance;
        }

        void After(std::chrono::milliseconds delay, std::function<void()> fn)
        {
            {
                std::lock_guard lock(_mutex);
                _jobs.push_back({ std::chrono::steady_clock::now() + delay, std::move(fn) });
            }
            _cv.notify_one();
        }

        void Start()
        {
            if (_running.exchange(true)) {
                return;
            }
            std::thread([this]() { Loop(); }).detach();
        }

    private:
        struct Job
        {
            std::chrono::steady_clock::time_point due;
            std::function<void()> fn;
        };

        void Loop()
        {
            std::unique_lock lock(_mutex);
            while (_running) {
                _cv.wait_for(lock, 100ms);
                const auto now = std::chrono::steady_clock::now();
                std::vector<std::function<void()>> ready;
                for (auto it = _jobs.begin(); it != _jobs.end();) {
                    if (it->due <= now) {
                        ready.push_back(std::move(it->fn));
                        it = _jobs.erase(it);
                    } else {
                        ++it;
                    }
                }
                if (ready.empty()) {
                    continue;
                }
                lock.unlock();
                for (auto& fn : ready) {
                    RunOnGameThread(std::move(fn));
                }
                lock.lock();
            }
        }

        std::mutex _mutex;
        std::condition_variable _cv;
        std::vector<Job> _jobs;
        std::atomic<bool> _running{false};
    };

    // ------------------------------------------------------------------------------------
    // Papyrus static calls with an optional result callback.
    // ------------------------------------------------------------------------------------
    class ResultCallback : public RE::BSScript::IStackCallbackFunctor
    {
    public:
        explicit ResultCallback(std::function<void(const RE::BSScript::Variable&)> fn) :
            _fn(std::move(fn))
        {}

        void operator()(RE::BSScript::Variable a_result) override
        {
            if (_fn) {
                _fn(a_result);
            }
        }

        bool CanSave() const override { return false; }
        void SetObject(const RE::BSTSmartPointer<RE::BSScript::Object>&) override {}

    private:
        std::function<void(const RE::BSScript::Variable&)> _fn;
    };

    template <class... Args>
    bool CallStatic(const char* scriptName, const char* functionName,
        std::function<void(const RE::BSScript::Variable&)> onResult, Args&&... args)
    {
        auto vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
        if (!vm) {
            return false;
        }
        RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> callback;
        if (onResult) {
            callback.reset(new ResultCallback(std::move(onResult)));
        }
        // Arguments are passed by value (MakeFunctionArguments rejects lvalue references).
        auto arguments = RE::MakeFunctionArguments(static_cast<std::decay_t<Args>>(std::forward<Args>(args))...);
        const bool ok = vm->DispatchStaticCall(scriptName, functionName, arguments, callback);
        if (!ok) {
            logger::warn("Papyrus call {}.{} could not be dispatched", scriptName, functionName);
        }
        return ok;
    }

    std::string FileVersion(const char* path)
    {
        DWORD handle = 0;
        const DWORD size = GetFileVersionInfoSizeA(path, &handle);
        if (size == 0) {
            return {};
        }
        std::vector<char> data(size);
        if (!GetFileVersionInfoA(path, 0, size, data.data())) {
            return {};
        }
        VS_FIXEDFILEINFO* info = nullptr;
        UINT len = 0;
        if (!VerQueryValueA(data.data(), "\\", reinterpret_cast<void**>(&info), &len) || !info) {
            return {};
        }
        return std::format("{}.{}.{}", HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS), HIWORD(info->dwFileVersionLS));
    }

    // ------------------------------------------------------------------------------------
    // HTTP to the server plugin (settings and commands in, status, wounds and log tail out).
    // ------------------------------------------------------------------------------------
    // Length of the valid UTF-8 sequence starting at in[i], or 0 if the bytes there are not one.
    // (After a pull request by Francisco Estaba, #1.)
    std::size_t Utf8SequenceLength(const std::string& in, std::size_t i)
    {
        const auto b = [&](std::size_t k) { return static_cast<unsigned char>(in[k]); };
        const unsigned char c = b(i);
        std::size_t len = 0;
        unsigned char lo = 0x80, hi = 0xBF;  // allowed range of the second byte
        if (c >= 0xC2 && c <= 0xDF) {
            len = 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            len = 3;
            if (c == 0xE0) lo = 0xA0;  // overlong
            if (c == 0xED) hi = 0x9F;  // surrogates
        } else if (c >= 0xF0 && c <= 0xF4) {
            len = 4;
            if (c == 0xF0) lo = 0x90;  // overlong
            if (c == 0xF4) hi = 0x8F;  // above U+10FFFF
        } else {
            return 0;
        }
        if (i + len > in.size() || b(i + 1) < lo || b(i + 1) > hi) {
            return 0;
        }
        for (std::size_t k = 2; k < len; ++k) {
            if (b(i + k) < 0x80 || b(i + k) > 0xBF) {
                return 0;
            }
        }
        return len;
    }

    bool IsValidUtf8(const std::string& in)
    {
        for (std::size_t i = 0; i < in.size(); ++i) {
            if (static_cast<unsigned char>(in[i]) >= 0x80) {
                const auto len = Utf8SequenceLength(in, i);
                if (len == 0) {
                    return false;
                }
                i += len - 1;
            }
        }
        return true;
    }

    // Skyrim's own strings (names from plugins and string tables) are Windows-1252, not UTF-8.
    // The game and Papyrus keep the original bytes; only text sent to the server is converted.
    std::string ToUtf8(const std::string& in)
    {
        if (IsValidUtf8(in)) {
            return in;
        }
        const int wlen = MultiByteToWideChar(1252, 0, in.data(), static_cast<int>(in.size()), nullptr, 0);
        if (wlen <= 0) {
            return in;
        }
        std::wstring wide(static_cast<size_t>(wlen), L'\0');
        MultiByteToWideChar(1252, 0, in.data(), static_cast<int>(in.size()), wide.data(), wlen);
        const int len = WideCharToMultiByte(CP_UTF8, 0, wide.data(), wlen, nullptr, 0, nullptr, nullptr);
        if (len <= 0) {
            return in;
        }
        std::string out(static_cast<size_t>(len), '\0');
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), wlen, out.data(), len, nullptr, nullptr);
        return out;
    }

    // Always returns valid UTF-8 JSON string content: Windows-1252 text is converted, anything
    // still invalid becomes U+FFFD, so one odd name cannot make the server drop a whole report.
    std::string JsonEscape(const std::string& raw)
    {
        const std::string in = ToUtf8(raw);
        std::string out;
        out.reserve(in.size() + 8);
        for (std::size_t i = 0; i < in.size(); ++i) {
            const auto c = static_cast<unsigned char>(in[i]);
            if (c >= 0x80) {
                const std::size_t len = Utf8SequenceLength(in, i);
                if (len == 0) {
                    out += "\xEF\xBF\xBD";
                } else {
                    out.append(in, i, len);
                    i += len - 1;
                }
                continue;
            }
            switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    out += std::format("\\u{:04x}", c);
                } else {
                    out += static_cast<char>(c);
                }
            }
        }
        return out;
    }

    // Cuts text to at most maxBytes without splitting a UTF-8 sequence.
    std::string CutUtf8(std::string text, size_t maxBytes)
    {
        if (text.size() <= maxBytes) {
            return text;
        }
        size_t end = maxBytes;
        while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) {
            --end;
        }
        text.resize(end);
        return text;
    }

    // Reads the JSON value of "key" in a flat object written by CHIM or the server half: a string (unescaped) or
    // the raw text of a number or literal. Enough for the command push; not a general JSON parser.
    std::optional<std::string> JsonField(const std::string& json, std::string_view key)
    {
        const std::string needle = std::format("\"{}\"", key);
        for (auto pos = json.find(needle); pos != std::string::npos; pos = json.find(needle, pos + 1)) {
            auto i = json.find_first_not_of(" \t\r\n", pos + needle.size());
            if (i == std::string::npos || json[i] != ':') {
                continue;
            }
            i = json.find_first_not_of(" \t\r\n", i + 1);
            if (i == std::string::npos) {
                return std::nullopt;
            }
            if (json[i] != '"') {
                const auto end = json.find_first_of(",}] \t\r\n", i);
                return json.substr(i, end == std::string::npos ? std::string::npos : end - i);
            }
            std::string out;
            for (++i; i < json.size() && json[i] != '"'; ++i) {
                if (json[i] != '\\' || i + 1 >= json.size()) {
                    out += json[i];
                    continue;
                }
                const char c = json[++i];
                switch (c) {
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'u':
                    if (i + 4 < json.size()) {
                        unsigned code = 0;
                        try {
                            code = static_cast<unsigned>(std::stoul(json.substr(i + 1, 4), nullptr, 16));
                        } catch (...) {
                        }
                        i += 4;
                        if (code < 0x80) {
                            out += static_cast<char>(code);
                        } else if (code < 0x800) {
                            out += static_cast<char>(0xC0 | (code >> 6));
                            out += static_cast<char>(0x80 | (code & 0x3F));
                        } else {
                            out += static_cast<char>(0xE0 | (code >> 12));
                            out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                            out += static_cast<char>(0x80 | (code & 0x3F));
                        }
                    }
                    break;
                default: out += c; break;  // \" \ \/
                }
            }
            return out;
        }
        return std::nullopt;
    }

    // CHIM_API.GetPluginStatus codes: 2 = enabled.
    int PluginState()
    {
        return g_chim ? g_chim->pluginStatus(kPluginId) : 0;
    }

    bool ChimReady()
    {
        return PluginState() == 2;
    }

    std::string PluginStateText(int state)
    {
        switch (state) {
        case 0: return "not enabled";
        case 1: return "waiting for CHIM";
        case 2: return "enabled";
        case 3: return "turned off in CHIM";
        case 4: return "incompatible";
        case 5: return "failed";
        case 6: return "missing a required game file";
        default: return std::format("in state {}", state);
        }
    }

    // pluginSettingBool/Int/Float were added after level 1's first fields: check size first.
    bool HasTypedSettings()
    {
        return g_chim && g_chim->size >= offsetof(ChimApi::ChimApiV1, pluginSettingBool) + sizeof(g_chim->pluginSettingBool);
    }

    std::optional<std::string> SettingText(const char* key)
    {
        char buffer[64]{};
        const auto length = g_chim->pluginSetting(kPluginId, key, buffer, sizeof(buffer));
        if (length == 0 || length >= sizeof(buffer)) {
            return std::nullopt;
        }
        return std::string(buffer);
    }

    bool SettingBool(const char* key, bool def)
    {
        if (HasTypedSettings()) {
            return g_chim->pluginSettingBool(kPluginId, key, def);
        }
        const auto text = SettingText(key);
        return text == "true" ? true : text == "false" ? false : def;
    }

    float SettingFloat(const char* key, float def)
    {
        if (HasTypedSettings()) {
            const float value = g_chim->pluginSettingFloat(kPluginId, key, def);
            return std::isfinite(value) ? value : def;
        }
        try {
            const auto text = SettingText(key);
            return text ? std::stof(*text) : def;
        } catch (...) {
            return def;
        }
    }

    // Integers, and the severity enums ("1" to "3"), which CHIM keeps as text.
    int SettingInt(const char* key, int def, bool isEnum = false)
    {
        if (HasTypedSettings() && !isEnum) {
            return g_chim->pluginSettingInt(kPluginId, key, def);
        }
        try {
            const auto text = SettingText(key);
            return text ? std::stoi(*text) : def;
        } catch (...) {
            return def;
        }
    }

    // ------------------------------------------------------------------------------------
    // Counters reported to the server
    // ------------------------------------------------------------------------------------
    std::atomic<int> g_statHits{0};
    std::atomic<int> g_statWounds{0};
    std::atomic<int> g_statHealedMagic{0};
    std::atomic<int> g_statHealedRest{0};
    std::atomic<int> g_statHealedTime{0};
    std::atomic<int> g_statLogged{0};
    std::atomic<int> g_statOverlayApplied{0};
    std::atomic<int> g_statFailures{0};
    std::mutex g_lastErrorMutex;
    std::string g_lastError;

    void SetLastError(const std::string& error)
    {
        std::lock_guard lock(g_lastErrorMutex);
        g_lastError = error;
        ++g_statFailures;
    }

    std::mt19937& Rng()
    {
        static std::mt19937 rng{ std::random_device{}() };
        return rng;
    }

    // Some NPCs return an empty display name; fall back to the reference and base names.
    std::string ActorName(RE::Actor* actor)
    {
        if (!actor) {
            return "someone";
        }
        if (const char* n = actor->GetDisplayFullName(); n && n[0] != '\0') {
            return n;
        }
        if (const char* n = actor->GetName(); n && n[0] != '\0') {
            return n;
        }
        if (auto base = actor->GetActorBase()) {
            if (const char* n = base->GetName(); n && n[0] != '\0') {
                return n;
            }
        }
        return actor->IsPlayerRef() ? "the player" : "someone";
    }

    bool IsFemale(RE::Actor* actor)
    {
        auto base = actor ? actor->GetActorBase() : nullptr;
        return base && base->GetSex() == RE::SEX::kFemale;
    }

    float GameDays()
    {
        auto calendar = RE::Calendar::GetSingleton();
        return calendar ? calendar->GetCurrentGameTime() : 0.0f;
    }

    // Summoned or raised creatures (atronachs, spectral helpers, thralls) are never tracked.
    bool IsSummon(RE::Actor* actor)
    {
        if (!actor || actor->IsPlayerRef()) {
            return false;
        }
        if (actor->GetCommandingActor().get()) {
            return true;
        }
        auto base = actor->GetActorBase();
        return base && base->actorData.actorBaseFlags.all(RE::ACTOR_BASE_DATA::Flag::kSummonable);
    }

    bool HasActorKeyword(RE::Actor* actor, std::string_view keyword)
    {
        if (!actor) {
            return false;
        }
        if (auto race = actor->GetRace(); race && race->HasKeywordString(keyword)) {
            return true;
        }
        auto base = actor->GetActorBase();
        return base && base->HasKeywordString(keyword);
    }

    bool IsFollower(RE::Actor* actor)
    {
        if (!actor || actor->IsPlayerRef() || IsSummon(actor) || actor->IsDead()) {
            return false;
        }
        if (actor->IsPlayerTeammate()) {
            return true;
        }
        static RE::TESFaction* faction = RE::TESForm::LookupByID<RE::TESFaction>(kCurrentFollowerFaction);
        return faction && actor->IsInFaction(faction);
    }
}

// ========================================================================================
// Wound model
// ========================================================================================
namespace
{
    enum class Region : std::uint8_t
    {
        kHead,
        kChest,
        kBack,
        kLeftArm,
        kRightArm,
        kLeftLeg,
        kRightLeg,
        kTotal
    };

    enum class WType : std::uint8_t
    {
        kSlash,
        kPierce,
        kBlunt,
        kMaul,
        kBurn,
        kFrost,
        kShock,
        kTotal
    };

    // Keys shared with the server plugin (lib/chim_injury.php). Keep both sides in sync.
    constexpr std::array<const char*, 7> kRegionKeys = { "head", "chest", "back", "left_arm", "right_arm", "left_leg", "right_leg" };
    constexpr std::array<const char*, 7> kRegionLabels = { "head", "chest", "back", "left arm", "right arm", "left leg", "right leg" };
    constexpr std::array<const char*, 7> kTypeKeys = { "slash", "pierce", "blunt", "maul", "burn", "frost", "shock" };

    const char* RegionKey(Region r) { return kRegionKeys[static_cast<size_t>(r)]; }
    const char* RegionLabel(Region r) { return kRegionLabels[static_cast<size_t>(r)]; }
    const char* TypeKey(WType t) { return kTypeKeys[static_cast<size_t>(t)]; }

    bool IsCutType(WType t) { return t == WType::kSlash || t == WType::kPierce || t == WType::kMaul; }

    struct Wound
    {
        Region region{Region::kChest};
        WType type{WType::kSlash};
        std::uint8_t severity{1};  // 1 light, 2 medium, 3 severe
        bool treated{false};       // severe wound after healing magic: heals fully after sleeping
        bool arrow{false};
        float created{0.0f};       // game days
        float due{0.0f};           // game day when it heals by itself (0 = never)
        std::string by;            // attacker name
        std::string with;          // weapon or spell name
    };

    std::string WoundKey(const Wound& w) { return std::format("{}:{}", RegionKey(w.region), TypeKey(w.type)); }

    // Short English label (notifications and fallback event text). The server has its own longer text.
    std::string WoundLabel(const Wound& w)
    {
        const int s = std::clamp<int>(w.severity, 1, 3) - 1;
        const bool limb = w.region == Region::kLeftArm || w.region == Region::kRightArm || w.region == Region::kLeftLeg || w.region == Region::kRightLeg;
        switch (w.type) {
        case WType::kSlash:
            return std::array{ "shallow cut", "cut", "deep gash" }[s];
        case WType::kPierce:
            return w.arrow ? std::array{ "arrow graze", "arrow wound", "deep arrow wound" }[s]
                           : std::array{ "small stab wound", "stab wound", "deep stab wound" }[s];
        case WType::kBlunt:
            if (s == 2) {
                if (w.region == Region::kHead) return "concussion";
                if (w.region == Region::kChest || w.region == Region::kBack) return "cracked ribs";
                if (limb) return "possible fracture";
            }
            return std::array{ "bruise", "heavy bruising", "bad bruising" }[s];
        case WType::kMaul:
            return std::array{ "claw scratches", "bite wound", "deep mauling" }[s];
        case WType::kBurn:
            return std::array{ "minor burn", "burn", "severe burn" }[s];
        case WType::kFrost:
            return std::array{ "frostnip", "frostbite", "severe frostbite" }[s];
        case WType::kShock:
            return std::array{ "singed skin", "shock burn", "severe shock burn" }[s];
        default:
            return "wound";
        }
    }

    struct ActorWounds
    {
        std::string name;
        bool female{false};
        bool isPlayer{false};
        std::vector<Wound> wounds;
    };

    // All wound state lives on the game thread (event sinks forward to it with SKSE tasks).
    std::map<RE::FormID, ActorWounds> g_wounds;
    std::set<RE::FormID> g_tracked;      // player + current followers (refreshed every 2 s)
    bool g_gameReady{false};             // a save is loaded
    std::atomic<bool> g_stateDirty{true};
    std::uint64_t g_lastCommand{0};      // last executed page command (this session)

    RE::Actor* LookupActor(RE::FormID id)
    {
        return RE::TESForm::LookupByID<RE::Actor>(id);
    }

    bool IsTracked(RE::Actor* actor)
    {
        if (!actor || !g_settings.enabled) {
            return false;
        }
        if (actor->IsPlayerRef()) {
            return g_settings.trackPlayer;
        }
        return g_settings.trackFollowers && IsFollower(actor);
    }

    void RefreshTracked()
    {
        std::set<RE::FormID> tracked;
        if (auto player = RE::PlayerCharacter::GetSingleton(); player && g_settings.trackPlayer) {
            tracked.insert(player->GetFormID());
        }
        if (g_settings.trackFollowers) {
            if (auto lists = RE::ProcessLists::GetSingleton()) {
                for (auto& handle : lists->highActorHandles) {
                    auto actor = handle.get();
                    if (actor && IsFollower(actor.get())) {
                        tracked.insert(actor->GetFormID());
                    }
                }
            }
        }
        if (tracked != g_tracked) {
            g_tracked = std::move(tracked);
            g_stateDirty = true;
        }
    }

    ActorWounds& Entry(RE::Actor* actor)
    {
        auto& entry = g_wounds[actor->GetFormID()];
        entry.name = ActorName(actor);
        entry.female = IsFemale(actor);
        entry.isPlayer = actor->IsPlayerRef();
        return entry;
    }

    float HealDays(int severity)
    {
        return severity <= 1 ? g_settings.lightHealDays : severity == 2 ? g_settings.mediumHealDays : 0.0f;
    }
}

// ========================================================================================
// CHIM event log
// ========================================================================================
namespace
{
    // Records a plugin.chim-injury-framework.wound context event: the wounded actor in role "wounded", the sentence as
    // its text, event new|worse|treated|rested and severity 1 to 3. CHIM adds the NPCs nearby as witnesses.
    void LogToChim(RE::FormID actorId, const std::string& actorName, const std::string& event, int severity, const std::string& sentence)
    {
        if (!g_settings.logToChim) {
            return;
        }
        if (!ChimReady()) {
            SetLastError(g_chim ? std::format("CHIM plugin {} is {}", kPluginId, PluginStateText(PluginState())) : "CHIM not loaded");
            logger::info("Wound event for {} not sent: {}", actorName, g_chim ? PluginStateText(PluginState()) : "CHIM not loaded");
            return;
        }
        const std::uint32_t ids[] = { actorId };
        const char* roles[] = { "wounded" };
        const auto payload = std::format("{{\"text\":\"{}\",\"event\":\"{}\",\"severity\":{}}}", JsonEscape(CutUtf8(ToUtf8(sentence), 2000)), event,
            std::clamp(severity, 1, 3));
        if (g_chim->sendContextEventById(kWoundEvent, ids, roles, 1, payload.c_str())) {
            ++g_statLogged;
            logger::debug("Wound event for {} sent to CHIM", actorName);
        } else {
            SetLastError("CHIM did not accept the wound event (CHIM_API sendContextEvent)");
            logger::warn("CHIM did not accept the wound event for {}; chim.log says why", actorName);
        }
    }
}

// ========================================================================================
// Body overlays (RaceMenu / NiOverride). Optional: without RaceMenu nothing is drawn.
// ========================================================================================
namespace
{
    struct OverlayInfo
    {
        bool skeeLoaded{false};
        std::string skeeVersion;
        int numOverlays{6};
        bool playerOnly{true};
    };

    OverlayInfo g_overlay;

    void DetectOverlays()
    {
        g_overlay.skeeLoaded = GetModuleHandleA("skee64.dll") != nullptr;
        if (g_overlay.skeeLoaded) {
            g_overlay.skeeVersion = FileVersion("Data\\SKSE\\Plugins\\skee64.dll");
        }
        g_overlay.numOverlays = std::clamp(static_cast<int>(GetPrivateProfileIntA("Overlays/Body", "iNumOverlays", 6, kSkeeIni)), 0, 32);
        g_overlay.playerOnly = GetPrivateProfileIntA("Overlays", "bPlayerOnly", 1, kSkeeIni) != 0;
        logger::info("RaceMenu (skee64.dll): {} {}, body overlay slots: {}, bPlayerOnly: {}", g_overlay.skeeLoaded ? "found" : "not found",
            g_overlay.skeeVersion, g_overlay.numOverlays, g_overlay.playerOnly);
    }

    struct OverlayWant
    {
        Region region{Region::kChest};
        std::string texture;
        float alpha{1.0f};
        std::int32_t color{0xFFFFFF};
        int priority{0};
    };

    std::string TextureFor(Region region, const Wound& w, bool female)
    {
        const bool cut = IsCutType(w.type);
        std::string name;
        switch (region) {
        case Region::kChest:
            name = cut ? "Wounds_Chest" : "Wounds_Torso_Bruises";
            break;
        case Region::kBack:
            // Wounds_Torso_Bruises sits on the front and side of the torso, so back bruises and burns
            // use the small back texture, tinted (ColorFor).
            name = cut && w.severity > 1 ? "Wounds_Back_Long" : "Wounds_Smaller_Back";
            break;
        case Region::kLeftArm:
            name = cut ? (w.severity <= 1 ? "Wounds_Arm_Left_Small" : "Wounds_Arm_Left_Long") : "Wounds_Arm_Left_Bruise";
            break;
        case Region::kRightArm:
            name = cut ? "Wounds_Arm_Right" : "Wounds_Arm_Right_Bruise";
            break;
        case Region::kLeftLeg:
            name = cut ? "Wounds_Legs_Left" : "Wounds_Legs_Left_Bruises";
            break;
        case Region::kRightLeg:
            name = cut ? "Wounds_Legs_Right" : "Wounds_Legs_Right_Bruises";
            break;
        default:
            return {};  // no head overlays yet
        }
        return std::format("{}{}\\{}.dds", kTextureRoot, female ? "Female" : "Male", name);
    }

    std::int32_t ColorFor(Region region, WType type)
    {
        switch (type) {
        case WType::kBlunt: return region == Region::kBack ? 0xA07890 : 0xFFFFFF;  // back: tinted abrasion texture
        case WType::kBurn: return 0xD9773F;
        case WType::kFrost: return 0x8FB8FF;
        case WType::kShock: return 0xC8A8FF;
        default: return 0xFFFFFF;
        }
    }

    float AlphaFor(const Wound& w)
    {
        float alpha = w.severity <= 1 ? 0.5f : w.severity == 2 ? 0.8f : (w.treated ? 0.65f : 1.0f);
        return std::clamp(alpha * static_cast<float>(g_settings.overlayStrength) / 100.0f, 0.05f, 1.0f);
    }

    // Worst wound per body region, most important first; one overlay slot per texture.
    std::vector<OverlayWant> DesiredOverlays(RE::FormID id, bool isPlayer)
    {
        std::vector<OverlayWant> out;
        if (!g_settings.enabled || !g_settings.showOverlays || (isPlayer && !g_settings.showOnPlayer)) {
            return out;
        }
        auto it = g_wounds.find(id);
        if (it == g_wounds.end()) {
            return out;
        }
        std::map<Region, const Wound*> worst;
        auto rank = [](const Wound& w) { return w.severity * 4 + (w.treated ? 0 : 2) + (IsCutType(w.type) ? 1 : 0); };
        for (auto& w : it->second.wounds) {
            if (w.region == Region::kHead) {
                continue;
            }
            auto& slot = worst[w.region];
            if (!slot || rank(w) > rank(*slot)) {
                slot = &w;
            }
        }
        std::set<std::string> textures;
        for (auto& [region, w] : worst) {
            OverlayWant want;
            want.region = region;
            want.texture = TextureFor(region, *w, it->second.female);
            want.alpha = AlphaFor(*w);
            want.color = ColorFor(region, w->type);
            want.priority = rank(*w);
            if (!want.texture.empty() && textures.insert(ToLower(want.texture)).second) {
                out.push_back(std::move(want));
            }
        }
        std::stable_sort(out.begin(), out.end(), [](auto& a, auto& b) { return a.priority > b.priority; });
        return out;
    }

    std::string Signature(const std::vector<OverlayWant>& wants)
    {
        std::string sig;
        for (auto& w : wants) {
            sig += std::format("{}|{:.2f}|{:06X};", w.texture, w.alpha, w.color);
        }
        return sig;
    }

    std::string SlotNode(int index) { return std::format("Body [Ovl{}]", index); }

    struct OverlayState
    {
        bool busy{false};
        bool again{false};
        bool applied{false};
        std::string sig;
        RE::NiAVObject* root{nullptr};  // 3D the overlays were applied to (reloaded 3D needs a new pass)
        int shown{0};
        int wanted{0};
    };

    std::unordered_map<RE::FormID, OverlayState> g_overlayState;
    // Actors that may carry our (persisted) overlays, kept in the save: a wound that heals while the
    // actor is away still gets its overlay removed when they show up again (issue #2).
    std::set<RE::FormID> g_painted;
    std::atomic<int> g_overlaySlotsShort{0};

    struct SlotQuery
    {
        std::mutex mutex;
        RE::FormID id{0};
        bool female{false};
        std::vector<std::string> textures;
        int remaining{0};
        bool finished{false};
    };

    void RequestOverlays(RE::Actor* actor);

    void ApplySlots(const std::shared_ptr<SlotQuery>& query)
    {
        auto& state = g_overlayState[query->id];
        state.busy = false;
        auto actor = LookupActor(query->id);
        if (!actor || !actor->Is3DLoaded()) {
            state.applied = false;
            return;
        }
        RE::TESObjectREFR* ref = actor;
        const bool female = query->female;
        auto wants = DesiredOverlays(query->id, actor->IsPlayerRef());

        std::vector<int> owned;
        std::vector<int> freeSlots;
        std::vector<std::string> current;
        {
            std::lock_guard lock(query->mutex);
            current = query->textures;
        }
        for (int i = static_cast<int>(current.size()) - 1; i >= 0; --i) {
            const auto tex = ToLower(current[static_cast<size_t>(i)]);
            if (tex.find("chiminjury") != std::string::npos) {
                owned.push_back(i);
            } else if (tex.empty() || tex.find("default.dds") != std::string::npos) {
                freeSlots.push_back(i);  // highest index first: RaceMenu body paints usually start at slot 0
            }
        }

        // Keep slots that already show the wanted texture, then reuse our other slots, then free ones.
        std::map<int, const OverlayWant*> assigned;
        std::vector<const OverlayWant*> pending;
        for (auto& want : wants) {
            const auto tex = ToLower(want.texture);
            auto it = std::find_if(owned.begin(), owned.end(), [&](int slot) {
                return !assigned.contains(slot) && ToLower(current[static_cast<size_t>(slot)]) == tex;
            });
            if (it != owned.end()) {
                assigned[*it] = &want;
            } else {
                pending.push_back(&want);
            }
        }
        std::vector<int> available;
        for (int slot : owned) {
            if (!assigned.contains(slot)) {
                available.push_back(slot);
            }
        }
        available.insert(available.end(), freeSlots.begin(), freeSlots.end());
        size_t next = 0;
        int dropped = 0;
        for (auto* want : pending) {
            if (next < available.size()) {
                assigned[available[next++]] = want;
            } else {
                ++dropped;
            }
        }
        if (dropped > 0) {
            ++g_overlaySlotsShort;
            logger::info("{}: {} wound overlay(s) not shown, no free RaceMenu body overlay slot (iNumOverlays={})",
                ActorName(actor), dropped, g_overlay.numOverlays);
        }

        if (!actor->IsPlayerRef() && !assigned.empty()) {
            CallStatic(kNio, "AddOverlays", nullptr, ref);
        }
        for (auto& [slot, want] : assigned) {
            const auto node = SlotNode(slot);
            CallStatic(kNio, "AddNodeOverrideString", nullptr, ref, female, node, static_cast<std::int32_t>(9), static_cast<std::int32_t>(0), want->texture, true);
            CallStatic(kNio, "AddNodeOverrideInt", nullptr, ref, female, node, static_cast<std::int32_t>(7), static_cast<std::int32_t>(-1), want->color, true);
            CallStatic(kNio, "AddNodeOverrideFloat", nullptr, ref, female, node, static_cast<std::int32_t>(8), static_cast<std::int32_t>(-1), want->alpha, true);
            ++g_statOverlayApplied;
        }
        for (int slot : owned) {
            if (assigned.contains(slot)) {
                continue;
            }
            const auto node = SlotNode(slot);
            CallStatic(kNio, "RemoveAllNodeNameOverrides", nullptr, ref, female, node);
            CallStatic(kNio, "AddNodeOverrideString", nullptr, ref, female, node, static_cast<std::int32_t>(9), static_cast<std::int32_t>(0), std::string(kDefaultOverlay), false);
            CallStatic(kNio, "AddNodeOverrideFloat", nullptr, ref, female, node, static_cast<std::int32_t>(8), static_cast<std::int32_t>(-1), 0.0f, false);
        }
        if (!assigned.empty()) {
            g_painted.insert(query->id);
        } else {
            g_painted.erase(query->id);  // every slot of ours has just been cleared
        }
        state.applied = true;
        state.sig = Signature(wants) + (female ? "F" : "M");
        state.root = actor->Get3D();
        state.shown = static_cast<int>(assigned.size());
        state.wanted = static_cast<int>(wants.size());
        logger::debug("{}: {} wound overlay(s) shown, {} slot(s) ours before, {} free", ActorName(actor), assigned.size(), owned.size(), freeSlots.size());
        if (state.again) {
            state.again = false;
            RequestOverlays(actor);
        }
    }

    void FinishQuery(const std::shared_ptr<SlotQuery>& query)
    {
        {
            std::lock_guard lock(query->mutex);
            if (query->finished) {
                return;
            }
            query->finished = true;
        }
        RunOnGameThread([query]() { ApplySlots(query); });
    }

    // Reads which body overlay slots are free or ours, then applies the wanted overlays.
    void RequestOverlays(RE::Actor* actor)
    {
        if (!actor || !g_overlay.skeeLoaded || g_overlay.numOverlays <= 0 || !g_gameReady) {
            return;
        }
        auto& state = g_overlayState[actor->GetFormID()];
        if (!actor->Is3DLoaded()) {
            state.applied = false;
            return;
        }
        const bool female = IsFemale(actor);
        const auto sig = Signature(DesiredOverlays(actor->GetFormID(), actor->IsPlayerRef())) + (female ? "F" : "M");
        if (state.busy) {
            state.again = true;
            return;
        }
        if (state.applied && state.sig == sig && state.root == actor->Get3D()) {
            return;
        }
        state.busy = true;
        auto query = std::make_shared<SlotQuery>();
        query->id = actor->GetFormID();
        query->female = female;
        query->textures.resize(static_cast<size_t>(g_overlay.numOverlays));
        query->remaining = g_overlay.numOverlays;
        RE::TESObjectREFR* ref = actor;
        for (int i = 0; i < g_overlay.numOverlays; ++i) {
            const bool ok = CallStatic(kNio, "GetNodeOverrideString",
                [query, i](const RE::BSScript::Variable& result) {
                    bool done = false;
                    {
                        std::lock_guard lock(query->mutex);
                        if (result.IsString()) {
                            query->textures[static_cast<size_t>(i)] = std::string(result.GetString());
                        }
                        done = --query->remaining == 0;
                    }
                    if (done) {
                        FinishQuery(query);
                    }
                },
                ref, female, SlotNode(i), static_cast<std::int32_t>(9), static_cast<std::int32_t>(0));
            if (!ok) {
                state.busy = false;
                SetLastError("NiOverride (RaceMenu) Papyrus functions not available");
                return;
            }
        }
        // Watchdog: if Papyrus never answers, carry on with what we have.
        Scheduler::Get().After(5000ms, [query]() {
            bool late = false;
            {
                std::lock_guard lock(query->mutex);
                late = !query->finished && query->remaining > 0;
                if (late) {
                    // Unknown slots must not be treated as free.
                    for (auto& t : query->textures) {
                        if (t.empty()) {
                            t = "unknown";
                        }
                    }
                }
            }
            if (late) {
                logger::warn("RaceMenu did not answer the overlay slot query in time");
                FinishQuery(query);
            }
        });
    }
}

// ========================================================================================
// Animation state keywords. Optional: an animation pack can ship CHIMInjury_Animations.esp
// (keywords only) and use HasKeyword conditions in OAR/DAR. The keywords are added to the
// wounded actor's base form at runtime (like KID) and removed when the wounds heal.
// ========================================================================================
namespace
{
    constexpr const char* kAnimPlugin = "CHIMInjury_Animations.esp";
    // Order = form IDs 0x800, 0x801, ... in CHIMInjury_Animations.esp. Keep in sync with tools/make_anim_plugin.py.
    constexpr std::array<const char*, 24> kAnimKeywords = {
        "CHIMInjury_Anim_Concussion", "CHIMInjury_Anim_SkullBroken", "CHIMInjury_Anim_SkullSevere",
        "CHIMInjury_Anim_TorsoCut", "CHIMInjury_Anim_TorsoCutTreated", "CHIMInjury_Anim_RibsSoft", "CHIMInjury_Anim_RibsMiddle", "CHIMInjury_Anim_RibsSevere",
        "CHIMInjury_Anim_ArmLCut", "CHIMInjury_Anim_ArmLCutTreated", "CHIMInjury_Anim_ArmLBroken", "CHIMInjury_Anim_ArmLSplinted",
        "CHIMInjury_Anim_ArmRCut", "CHIMInjury_Anim_ArmRCutTreated", "CHIMInjury_Anim_ArmRBroken", "CHIMInjury_Anim_ArmRSplinted",
        "CHIMInjury_Anim_LegLCut", "CHIMInjury_Anim_LegLCutTreated", "CHIMInjury_Anim_LegLBroken", "CHIMInjury_Anim_LegLSplinted",
        "CHIMInjury_Anim_LegRCut", "CHIMInjury_Anim_LegRCutTreated", "CHIMInjury_Anim_LegRBroken", "CHIMInjury_Anim_LegRSplinted",
    };
    enum AnimBit : std::uint32_t
    {
        kAnimConcussion = 0, kAnimSkullBroken, kAnimSkullSevere,
        kAnimTorsoCut, kAnimTorsoCutTreated, kAnimRibsSoft, kAnimRibsMiddle, kAnimRibsSevere,
        kAnimLimbBase  // 4 per limb: cut, cut treated, broken, splinted; limbs: arm L, arm R, leg L, leg R
    };

    std::array<RE::BGSKeyword*, 24> g_animKw{};
    bool g_animReady{false};
    std::unordered_map<RE::FormID, std::uint32_t> g_animApplied;  // base NPC -> keyword bits we added

    // Episodes: the wounded animations play for a few seconds, then pause, then play again.
    struct AnimPhase
    {
        bool on{false};
        std::chrono::steady_clock::time_point until{};
    };
    std::unordered_map<RE::FormID, AnimPhase> g_animPhase;  // actor -> current episode

    float RandomSeconds(float lo, float hi)
    {
        std::uniform_real_distribution<float> dist(lo, std::max(lo, hi));
        return dist(Rng());
    }

    void DetectAnimKeywords()
    {
        auto data = RE::TESDataHandler::GetSingleton();
        int found = 0;
        for (size_t i = 0; i < kAnimKeywords.size(); ++i) {
            RE::BGSKeyword* kw = data ? data->LookupForm<RE::BGSKeyword>(static_cast<RE::FormID>(0x800 + i), kAnimPlugin) : nullptr;
            if (!kw) {
                kw = RE::TESForm::LookupByEditorID<RE::BGSKeyword>(kAnimKeywords[i]);
            }
            g_animKw[i] = kw;
            found += kw ? 1 : 0;
        }
        g_animReady = found == static_cast<int>(kAnimKeywords.size());
        logger::info("Wound animation keywords ({}): {}/{} found{}", kAnimPlugin, found, kAnimKeywords.size(),
            g_animReady ? "" : found == 0 ? " (no animation pack installed)" : " (incomplete plugin, animations off)");
    }

    std::uint32_t AnimMask(RE::FormID id)
    {
        auto it = g_wounds.find(id);
        if (!g_settings.enabled || !g_settings.animations || it == g_wounds.end()) {
            return 0;
        }
        std::uint32_t mask = 0;
        auto set = [&](std::uint32_t bit) { mask |= 1u << bit; };
        for (auto& w : it->second.wounds) {
            if (w.severity < g_settings.animMinSeverity) {
                continue;
            }
            const bool blunt = w.type == WType::kBlunt;
            const bool severe = w.severity >= 3;
            int limb = -1;
            switch (w.region) {
            case Region::kHead:
                if (blunt) {
                    set(severe ? kAnimSkullBroken : kAnimConcussion);
                    if (severe && !w.treated) {
                        set(kAnimSkullSevere);
                    }
                } else if (severe && !w.treated) {
                    set(kAnimConcussion);
                }
                break;
            case Region::kChest:
            case Region::kBack:
                if (blunt) {
                    set(!severe ? kAnimRibsSoft : w.treated ? kAnimRibsMiddle : kAnimRibsSevere);
                } else {
                    set(w.treated ? kAnimTorsoCutTreated : kAnimTorsoCut);
                }
                break;
            case Region::kLeftArm: limb = 0; break;
            case Region::kRightArm: limb = 1; break;
            case Region::kLeftLeg: limb = 2; break;
            case Region::kRightLeg: limb = 3; break;
            default: break;
            }
            if (limb >= 0) {
                const std::uint32_t base = kAnimLimbBase + static_cast<std::uint32_t>(limb) * 4;
                if (!blunt) {
                    set(base + (w.treated ? 1 : 0));
                } else if (severe) {
                    set(base + (w.treated ? 3 : 2));
                }
            }
        }
        // An open wound wins over a treated one in the same place.
        auto exclusive = [&](std::uint32_t open, std::uint32_t treated) {
            if (mask & (1u << open)) {
                mask &= ~(1u << treated);
            }
        };
        exclusive(kAnimTorsoCut, kAnimTorsoCutTreated);
        for (std::uint32_t limb = 0; limb < 4; ++limb) {
            exclusive(kAnimLimbBase + limb * 4, kAnimLimbBase + limb * 4 + 1);
            exclusive(kAnimLimbBase + limb * 4 + 2, kAnimLimbBase + limb * 4 + 3);
        }
        return mask;
    }

    void SetAnimBits(RE::TESNPC* npc, std::uint32_t want)
    {
        if (!npc) {
            return;
        }
        auto found = g_animApplied.find(npc->GetFormID());
        if ((found == g_animApplied.end() ? 0u : found->second) == want) {
            return;
        }
        auto& have = g_animApplied[npc->GetFormID()];
        for (size_t i = 0; i < g_animKw.size(); ++i) {
            const std::uint32_t bit = 1u << i;
            if (!g_animKw[i] || ((have ^ want) & bit) == 0) {
                continue;
            }
            if (want & bit) {
                npc->AddKeyword(g_animKw[i]);
            } else {
                npc->RemoveKeyword(g_animKw[i]);
            }
        }
        logger::debug("Animation keywords of {} ({:08X}): {:06X}", npc->GetName(), npc->GetFormID(), want);
        have = want;
        if (want == 0) {
            g_animApplied.erase(npc->GetFormID());
        }
    }

    void ApplyAnimKeywords(RE::Actor* actor)
    {
        if (!g_animReady || !actor) {
            return;
        }
        auto want = AnimMask(actor->GetFormID());
        if (want == 0 || !g_settings.animEpisodes) {
            g_animPhase.erase(actor->GetFormID());
        } else {
            const auto now = std::chrono::steady_clock::now();
            auto [it, fresh] = g_animPhase.try_emplace(actor->GetFormID());
            auto& phase = it->second;
            if (fresh || now >= phase.until) {
                phase.on = fresh ? true : !phase.on;  // a new wound starts with an episode right away
                const float seconds = phase.on ? RandomSeconds(g_settings.animOnMin, g_settings.animOnMax)
                                               : RandomSeconds(g_settings.animOffMin, g_settings.animOffMax);
                phase.until = now + std::chrono::milliseconds(static_cast<int>(seconds * 1000.0f));
            }
            if (!phase.on) {
                want = 0;
            }
        }
        auto npc = actor->GetActorBase();
        SetAnimBits(npc, want);
    }

    void ClearAnimKeywords()
    {
        std::vector<RE::FormID> bases;
        for (auto& [id, bits] : g_animApplied) {
            bases.push_back(id);
        }
        for (auto id : bases) {
            SetAnimBits(RE::TESForm::LookupByID<RE::TESNPC>(id), 0);
        }
        g_animApplied.clear();
    }
}

// ========================================================================================
// Spoken reactions: a follower cries out at a severe wound in combat, talks about the injuries
// after the fight, or reacts to being healed. The game asks CHIM for a turn on the wound event
// type (CHIM_API requestTurn); the server half decides (chance, cooldown) and writes the line's
// instruction from the configured texts.
// ========================================================================================
namespace
{
    std::atomic<int> g_statReactions{0};
    constexpr float kSpeakRangeUnits = 3000.0f;  // ~43 m

    float DistanceToPlayer(RE::Actor* actor)
    {
        auto player = RE::PlayerCharacter::GetSingleton();
        return player && actor ? player->GetPosition().GetDistance(actor->GetPosition()) : 1e9f;
    }

    bool CanSpeak(RE::Actor* actor)
    {
        return actor && !actor->IsPlayerRef() && IsFollower(actor) && actor->Is3DLoaded() && DistanceToPlayer(actor) <= kSpeakRangeUnits;
    }

    // Followers who could speak, nearest first.
    std::vector<RE::FormID> NearbySpeakers(RE::FormID exclude)
    {
        std::vector<std::pair<float, RE::Actor*>> found;
        if (auto lists = RE::ProcessLists::GetSingleton()) {
            for (auto& handle : lists->highActorHandles) {
                auto actor = handle.get();
                if (actor && actor->GetFormID() != exclude && CanSpeak(actor.get())) {
                    found.emplace_back(DistanceToPlayer(actor.get()), actor.get());
                }
            }
        }
        std::sort(found.begin(), found.end(), [](auto& a, auto& b) { return a.first < b.first; });
        std::vector<RE::FormID> ids;
        for (auto& [distance, actor] : found) {
            ids.push_back(actor->GetFormID());
        }
        return ids;
    }

    std::string WhoText(RE::Actor* actor)
    {
        const auto name = ActorName(actor);
        return actor && actor->IsPlayerRef() ? name + " (the player)" : name;
    }

    // One reaction on its way: the followers to ask in order, and the turn details.
    struct ReactRequest
    {
        std::vector<RE::FormID> speakers;
        size_t index{0};
        std::string kind;
        std::string details;  // the detailsJson of requestTurn
        bool combat{false};
    };

    // Skip reasons of the server half's policy (Injuries::claimReaction): the next follower would get the same answer.
    bool IsPolicySkip(std::string_view reason)
    {
        static constexpr std::string_view reasons[] = { "disabled", "kind_disabled", "unknown_kind", "unknown_event", "min_gap", "cooldown", "chance" };
        return std::find(std::begin(reasons), std::end(reasons), reason) != std::end(reasons);
    }

    void TryReact(std::unique_ptr<ReactRequest> request);

    // How the requested turn ended, on the game thread: 1 spoken, 0 skipped, -1 failed.
    void OnReactResult(int result, const char* reason, void* context)
    {
        std::unique_ptr<ReactRequest> request(static_cast<ReactRequest*>(context));
        const std::string why = reason ? reason : "";
        const auto name = ActorName(LookupActor(request->speakers[request->index]));
        if (result == 1) {
            ++g_statReactions;
            logger::info("Reaction ({}) spoken by {}", request->kind, name);
            Notify(std::format("reaction ({}) spoken by {}", request->kind, name));
            return;
        }
        if (result < 0 || IsPolicySkip(why) || why == "load") {
            logger::info("Reaction ({}) for {} {}: {}", request->kind, name, result < 0 ? "failed" : "skipped", why);
            Notify(std::format("reaction ({}) {}: {}", request->kind, result < 0 ? "failed" : "skipped", why));
            return;
        }
        logger::info("CHIM skipped the reaction for {} ({}), trying the next follower", name, why);
        ++request->index;
        TryReact(std::move(request));
    }

    void TryReact(std::unique_ptr<ReactRequest> request)
    {
        for (; request->index < request->speakers.size(); ++request->index) {
            const auto id = request->speakers[request->index];
            if (!CanSpeak(LookupActor(id))) {
                continue;
            }
            if (g_chim->requestTurnById(id, kWoundEvent, request->details.c_str(), request->combat, OnReactResult, request.get())) {
                logger::debug("Reaction ({}) asked of {}", request->kind, ActorName(LookupActor(id)));
                request.release();  // OnReactResult owns it now
                return;
            }
            logger::info("CHIM refused the reaction request for {}; chim.log says why", ActorName(LookupActor(id)));
        }
        logger::info("Reaction ({}): no follower could speak", request->kind);
    }

    // kind: combat | after_fight | heal. speakers: preferred speaker first.
    void RequestReaction(const std::string& kind, std::vector<RE::FormID> speakers, const std::string& details, bool combat)
    {
        if (!g_settings.enabled || !g_settings.reactions || !g_gameReady) {
            return;
        }
        std::vector<RE::FormID> unique;
        for (auto id : speakers) {
            if (id != 0 && std::find(unique.begin(), unique.end(), id) == unique.end()) {
                unique.push_back(id);
            }
        }
        if (unique.size() > 3) {
            unique.resize(3);
        }
        if (unique.empty()) {
            logger::debug("Reaction ({}): nobody nearby to speak", kind);
            return;
        }
        if (!ChimReady()) {
            logger::info("Reaction ({}) skipped: CHIM plugin {} is {}", kind, kPluginId, g_chim ? PluginStateText(PluginState()) : "not loaded");
            return;
        }
        auto request = std::make_unique<ReactRequest>();
        request->speakers = std::move(unique);
        request->kind = kind;
        request->combat = combat;
        // detailsJson holds at most 2 KiB.
        for (size_t cut = 1500;; cut -= 300) {
            request->details = std::format("{{\"kind\":\"{}\",\"details\":\"{}\",\"combat\":{}}}", kind, JsonEscape(CutUtf8(ToUtf8(details), cut)), combat);
            if (request->details.size() <= 2000 || cut <= 300) {
                break;
            }
        }
        TryReact(std::move(request));
    }

    // --- injuries of the current fight ----------------------------------------------------
    struct FightNote
    {
        RE::FormID id{0};
        std::string who;
        bool follower{false};
        int severity{0};
        std::string text;
    };
    std::vector<FightNote> g_fightNotes;
    bool g_playerInCombat{false};
    std::uint64_t g_fightGeneration{0};

    void NoteFightWound(RE::Actor* actor, const Wound& w, const std::string& source)
    {
        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player || !player->IsInCombat() || w.severity < 2) {
            return;
        }
        const auto text = std::format("{} on the {}", WoundLabel(w), RegionLabel(w.region));
        auto it = std::find_if(g_fightNotes.begin(), g_fightNotes.end(), [&](auto& n) { return n.id == actor->GetFormID(); });
        if (it == g_fightNotes.end()) {
            g_fightNotes.push_back({ actor->GetFormID(), WhoText(actor), !actor->IsPlayerRef(), w.severity, text });
        } else if (w.severity >= it->severity) {
            it->severity = w.severity;
            it->text = text + (it->text.empty() || it->text == text ? "" : ", besides " + it->text);
        }
        if (w.severity >= 3) {
            // Badly hurt right now: the wounded follower cries out, or a follower near the player does.
            std::vector<RE::FormID> speakers;
            if (CanSpeak(actor)) {
                speakers.push_back(actor->GetFormID());
            }
            for (auto id : NearbySpeakers(actor->GetFormID())) {
                speakers.push_back(id);
            }
            RequestReaction("combat", speakers, std::format("{} was badly hurt: {}{}.", WhoText(actor), text, source), true);
        }
    }

    void FinishFightReaction(std::uint64_t generation)
    {
        auto player = RE::PlayerCharacter::GetSingleton();
        if (generation != g_fightGeneration || !player || player->IsInCombat()) {
            return;
        }
        auto notes = std::move(g_fightNotes);
        g_fightNotes.clear();
        if (notes.empty()) {
            return;
        }
        std::stable_sort(notes.begin(), notes.end(), [](auto& a, auto& b) { return a.severity > b.severity; });
        std::vector<RE::FormID> speakers;
        for (auto& n : notes) {
            if (n.follower && CanSpeak(LookupActor(n.id))) {
                speakers.push_back(n.id);
            }
        }
        for (auto id : NearbySpeakers(0)) {
            speakers.push_back(id);
        }
        std::string details;
        for (size_t i = 0; i < notes.size() && i < 3; ++i) {
            details += (i == 0 ? "" : "; ") + std::format("{}: {}", notes[i].who, notes[i].text);
        }
        RequestReaction("after_fight", speakers, details + ".", false);
    }

    // Called every 2 s: notices when the player's fight ends and schedules the after-fight reaction.
    void WatchFight()
    {
        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player) {
            return;
        }
        const bool inCombat = player->IsInCombat();
        if (inCombat && !g_playerInCombat) {
            g_playerInCombat = true;
            ++g_fightGeneration;  // a pending after-fight reaction becomes stale
        } else if (!inCombat && g_playerInCombat) {
            g_playerInCombat = false;
            const auto generation = ++g_fightGeneration;
            if (!g_fightNotes.empty()) {
                std::uniform_int_distribution<int> delay(5000, 12000);
                Scheduler::Get().After(std::chrono::milliseconds(delay(Rng())), [generation]() { FinishFightReaction(generation); });
            }
        }
    }

    void ReactToHeal(RE::Actor* actor, RE::Actor* healer, const std::string& how, const std::vector<std::string>& closed,
        const std::vector<std::string>& treated)
    {
        std::vector<RE::FormID> speakers;
        if (CanSpeak(actor)) {
            speakers.push_back(actor->GetFormID());  // the healed follower
        } else if (actor->IsPlayerRef() && healer && healer != actor && CanSpeak(healer)) {
            speakers.push_back(healer->GetFormID());  // a follower healed the player
        } else {
            return;
        }
        std::string details;
        if (!healer || healer == actor) {
            details = std::format("{} used {} on their own wounds.", WhoText(actor), how);
        } else {
            details = std::format("{} healed {} with {}.", WhoText(healer), WhoText(actor), how);
        }
        auto join = [](const std::vector<std::string>& items) {
            std::string out;
            for (size_t i = 0; i < items.size(); ++i) {
                out += (i == 0 ? "" : (i + 1 == items.size() ? " and " : ", ")) + items[i];
            }
            return out;
        };
        if (!closed.empty()) {
            details += std::format(" Closed: {}.", join(closed));
        }
        if (!treated.empty()) {
            details += std::format(" Treated but still painful, needs a night's rest in a bed: {}.", join(treated));
        }
        auto player = RE::PlayerCharacter::GetSingleton();
        RequestReaction("heal", speakers, details, player && player->IsInCombat());
    }
}

// ========================================================================================
// Wounds: creation, healing, sleeping
// ========================================================================================
namespace
{
    float Health(RE::Actor* actor)
    {
        return actor->AsActorValueOwner()->GetActorValue(RE::ActorValue::kHealth);
    }

    float MaxHealth(RE::Actor* actor)
    {
        return std::max(1.0f, actor->AsActorValueOwner()->GetPermanentActorValue(RE::ActorValue::kHealth));
    }

    std::string DisplayName(RE::Actor* actor)
    {
        return actor && actor->IsPlayerRef() ? "You" : ActorName(actor);
    }

    std::string Possessive(const std::string& name)
    {
        if (!name.empty() && (name.back() == 's' || name.back() == 'S')) {
            return name + "'";
        }
        return name + "'s";
    }

    void OverlaysChanged(RE::FormID id)
    {
        g_stateDirty = true;
        if (auto actor = LookupActor(id)) {
            RequestOverlays(actor);
            ApplyAnimKeywords(actor);
        }
    }

    std::string SourceText(const Wound& w)
    {
        if (!w.by.empty() && !w.with.empty()) {
            return std::format(", from {} {}", Possessive(w.by), w.with);
        }
        if (!w.by.empty()) {
            return std::format(", from {}", w.by);
        }
        if (!w.with.empty()) {
            return std::format(", from {}", w.with);
        }
        return {};
    }

    void AnnounceWound(RE::Actor* actor, const Wound& w, bool worse)
    {
        ++g_statWounds;
        const auto label = WoundLabel(w);
        logger::info("{} {}: {} on the {} (severity {}, type {}){}", ActorName(actor), worse ? "wound worse" : "wounded", label,
            RegionLabel(w.region), w.severity, TypeKey(w.type), SourceText(w));
        if (g_settings.notifications && w.severity >= g_settings.notifyMinSeverity) {
            Notify(std::format("{}: {} ({})", DisplayName(actor), label, RegionLabel(w.region)), true);
        }
        if (w.severity >= g_settings.logMinSeverity) {
            const auto name = ActorName(actor);
            LogToChim(actor->GetFormID(), name, worse ? "worse" : "new", w.severity,
                std::format("{} {} {} on the {}{}.", name, worse ? "now has a worse wound:" : "was wounded:", label, RegionLabel(w.region), SourceText(w)));
        }
        NoteFightWound(actor, w, SourceText(w));
    }

    // Adds a wound (or makes an existing one worse). Max `maxWounds` per actor.
    void AddWound(RE::Actor* actor, Wound w)
    {
        auto& entry = Entry(actor);
        const float now = GameDays();
        w.created = now;
        w.due = w.severity < 3 ? now + HealDays(w.severity) : 0.0f;
        auto same = std::find_if(entry.wounds.begin(), entry.wounds.end(), [&](auto& x) { return x.region == w.region && x.type == w.type; });
        if (same != entry.wounds.end()) {
            if (w.severity > same->severity) {
                *same = w;
                AnnounceWound(actor, *same, true);
                OverlaysChanged(actor->GetFormID());
            } else if (same->due > 0.0f) {
                same->due = std::max(same->due, now + HealDays(same->severity));  // fresh hit on the same wound: heals later
                g_stateDirty = true;
            }
            return;
        }
        if (static_cast<int>(entry.wounds.size()) >= g_settings.maxWounds) {
            // Full: a heavier wound replaces one in the same region, otherwise the lightest one.
            auto victimIt = std::find_if(entry.wounds.begin(), entry.wounds.end(), [&](auto& x) { return x.region == w.region; });
            if (victimIt == entry.wounds.end() || victimIt->severity > w.severity) {
                victimIt = std::min_element(entry.wounds.begin(), entry.wounds.end(), [](auto& a, auto& b) {
                    return a.severity != b.severity ? a.severity < b.severity : a.created < b.created;
                });
            }
            if (victimIt == entry.wounds.end() || victimIt->severity > w.severity) {
                logger::debug("{}: wound limit reached, new {} ignored", ActorName(actor), WoundLabel(w));
                return;
            }
            *victimIt = w;
            AnnounceWound(actor, *victimIt, false);
            OverlaysChanged(actor->GetFormID());
            return;
        }
        entry.wounds.push_back(w);
        AnnounceWound(actor, entry.wounds.back(), false);
        OverlaysChanged(actor->GetFormID());
    }

    // --- classification -------------------------------------------------------------------
    struct Classified
    {
        WType type{WType::kBlunt};
        bool arrow{false};
        std::string with;
    };

    std::optional<WType> ElementOf(RE::MagicItem* item)
    {
        if (!item) {
            return std::nullopt;
        }
        for (auto* effect : item->effects) {
            auto* mgef = effect ? effect->baseEffect : nullptr;
            if (!mgef || !(mgef->IsDetrimental() || mgef->IsHostile())) {
                continue;
            }
            switch (mgef->data.resistVariable) {
            case RE::ActorValue::kResistFire: return WType::kBurn;
            case RE::ActorValue::kResistFrost: return WType::kFrost;
            case RE::ActorValue::kResistShock: return WType::kShock;
            default: break;
            }
        }
        return std::nullopt;
    }

    RE::MagicItem* AsMagicItem(RE::TESForm* form)
    {
        if (!form) {
            return nullptr;
        }
        if (auto s = form->As<RE::SpellItem>()) return s;
        if (auto s = form->As<RE::ScrollItem>()) return s;
        if (auto s = form->As<RE::EnchantmentItem>()) return s;
        return nullptr;
    }

    std::optional<Classified> Classify(RE::FormID sourceId, RE::Actor* attacker, bool bash)
    {
        Classified c;
        const bool creature = attacker && !HasActorKeyword(attacker, "ActorTypeNPC");
        std::string raceId;
        if (attacker && attacker->GetRace()) {
            raceId = ToLower(attacker->GetRace()->GetFormEditorID());
        }
        const bool heavyCreature = raceId.find("giant") != std::string::npos || raceId.find("mammoth") != std::string::npos ||
                                   raceId.find("dwarven") != std::string::npos || raceId.find("centurion") != std::string::npos;
        auto* form = sourceId ? RE::TESForm::LookupByID(sourceId) : nullptr;
        if (bash) {
            c.type = WType::kBlunt;
            return c;
        }
        if (auto weap = form ? form->As<RE::TESObjectWEAP>() : nullptr) {
            if (const char* n = weap->GetName(); n && n[0] != '\0' && !weap->IsHandToHandMelee()) {
                c.with = n;
            }
            switch (weap->GetWeaponType()) {
            case RE::WEAPON_TYPE::kHandToHandMelee:
                c.type = creature && !heavyCreature ? WType::kMaul : WType::kBlunt;
                break;
            case RE::WEAPON_TYPE::kOneHandSword:
            case RE::WEAPON_TYPE::kTwoHandSword:
                c.type = weap->HasKeywordString("WeapTypeSpear") || weap->HasKeywordString("WeapTypePike") || weap->HasKeywordString("WeapTypeRapier")
                             ? WType::kPierce
                             : WType::kSlash;
                break;
            case RE::WEAPON_TYPE::kOneHandDagger:
                c.type = WType::kPierce;
                break;
            case RE::WEAPON_TYPE::kOneHandAxe:
                c.type = WType::kSlash;
                break;
            case RE::WEAPON_TYPE::kTwoHandAxe:
                c.type = weap->HasKeywordString("WeapTypeWarhammer") ? WType::kBlunt : WType::kSlash;
                break;
            case RE::WEAPON_TYPE::kOneHandMace:
                c.type = WType::kBlunt;
                break;
            case RE::WEAPON_TYPE::kStaff:
                c.type = ElementOf(weap->formEnchanting).value_or(WType::kBlunt);
                break;
            case RE::WEAPON_TYPE::kBow:
            case RE::WEAPON_TYPE::kCrossbow:
                c.type = WType::kPierce;
                c.arrow = true;
                break;
            default:
                c.type = WType::kBlunt;
                break;
            }
            if (weap->HasKeywordString("WeapTypeWhip") || weap->HasKeywordString("WeapTypeClaw")) {
                c.type = WType::kSlash;
            }
            return c;
        }
        if (auto item = AsMagicItem(form)) {
            auto element = ElementOf(item);
            if (!element) {
                return std::nullopt;  // other magic (poison, paralysis, ...) leaves no wound
            }
            c.type = *element;
            if (const char* n = item->GetName(); n && n[0] != '\0') {
                c.with = n;
            }
            return c;
        }
        if (form) {
            return std::nullopt;  // explosions, traps without a weapon, ...
        }
        if (attacker) {
            c.type = creature && !heavyCreature ? WType::kMaul : WType::kBlunt;  // natural attack without a weapon form
            return c;
        }
        return std::nullopt;
    }

    Region PickRegion(RE::Actor* victim, RE::Actor* attacker)
    {
        // head 8, torso 34, arms 14 + 14, legs 15 + 15
        static constexpr std::array<int, 6> weights = { 8, 34, 14, 14, 15, 15 };
        std::discrete_distribution<int> dist(weights.begin(), weights.end());
        switch (dist(Rng())) {
        case 0: return Region::kHead;
        case 1:
            if (attacker && victim) {
                const float angle = victim->GetHeadingAngle(attacker->GetPosition(), true);
                if (angle > 110.0f) {
                    return Region::kBack;
                }
            }
            return Region::kChest;
        case 2: return Region::kLeftArm;
        case 3: return Region::kRightArm;
        case 4: return Region::kLeftLeg;
        default: return Region::kRightLeg;
        }
    }

    // --- hits -------------------------------------------------------------------------------
    // The hit event has no damage amount: health is compared just before and shortly after the hit.
    struct HitInfo
    {
        RE::FormID victim{0};
        RE::ActorHandle attacker;
        RE::FormID source{0};
        bool power{false};
        bool sneak{false};
        bool bash{false};
        bool blocked{false};
    };

    struct PendingHit
    {
        HitInfo hit;
        float baseline{0.0f};
    };

    using Clock = std::chrono::steady_clock;
    std::unordered_map<RE::FormID, PendingHit> g_pending;
    std::unordered_map<RE::FormID, std::pair<float, Clock::time_point>> g_healthSample;
    std::unordered_map<RE::FormID, Clock::time_point> g_lastWoundAt;

    void EvaluateHit(RE::FormID id)
    {
        auto it = g_pending.find(id);
        if (it == g_pending.end()) {
            return;
        }
        const PendingHit pending = it->second;
        g_pending.erase(it);
        auto victim = LookupActor(id);
        if (!victim || victim->IsDead() || !g_gameReady) {
            return;
        }
        const auto now = Clock::now();
        const float health = Health(victim);
        const float maxHealth = std::max(MaxHealth(victim), pending.baseline);
        g_healthSample[id] = { health, now };
        const float drop = pending.baseline - health;
        const float pct = drop / maxHealth * 100.0f;
        const bool special = pending.hit.power || pending.hit.sneak;
        logger::debug("Hit on {}: health {:.0f} -> {:.0f} ({:.1f}% of {:.0f}), power={} sneak={} bash={} blocked={}", ActorName(victim),
            pending.baseline, health, pct, maxHealth, pending.hit.power, pending.hit.sneak, pending.hit.bash, pending.hit.blocked);
        if (drop < 0.5f || (pct < g_settings.minDamagePct && (!special || pending.hit.blocked))) {
            return;
        }
        if (auto last = g_lastWoundAt.find(id); last != g_lastWoundAt.end() && now - last->second < 1000ms) {
            return;
        }
        auto attackerPtr = pending.hit.attacker.get();
        RE::Actor* attacker = attackerPtr.get();
        auto classified = Classify(pending.hit.source, attacker, pending.hit.bash);
        if (!classified) {
            logger::debug("Hit on {}: source {:08X} leaves no wound", ActorName(victim), pending.hit.source);
            return;
        }
        int severity = pct >= g_settings.severeDamagePct ? 3 : pct >= g_settings.mediumDamagePct ? 2 : 1;
        if (special && !pending.hit.blocked) {
            ++severity;
        }
        if (health / maxHealth < 0.2f || victim->AsActorState()->IsBleedingOut()) {
            ++severity;
        }
        Wound w;
        w.region = PickRegion(victim, attacker);
        w.type = classified->type;
        w.arrow = classified->arrow;
        w.severity = static_cast<std::uint8_t>(std::clamp(severity, 1, 3));
        w.with = classified->with;
        if (attacker && attacker != victim) {
            w.by = ActorName(attacker);
        }
        g_lastWoundAt[id] = now;
        AddWound(victim, std::move(w));
    }

    void OnHit(HitInfo hit)
    {
        if (!g_gameReady || !g_settings.enabled) {
            return;
        }
        auto victim = LookupActor(hit.victim);
        if (!victim || victim->IsDead() || !IsTracked(victim)) {
            return;
        }
        ++g_statHits;
        if (auto it = g_pending.find(hit.victim); it != g_pending.end()) {
            auto& p = it->second.hit;
            p.power = p.power || hit.power;
            p.sneak = p.sneak || hit.sneak;
            p.blocked = p.blocked && hit.blocked;
            const bool oldWeapon = p.source && RE::TESForm::LookupByID<RE::TESObjectWEAP>(p.source);
            const bool newWeapon = hit.source && RE::TESForm::LookupByID<RE::TESObjectWEAP>(hit.source);
            if (!oldWeapon && newWeapon) {
                p.source = hit.source;
                p.attacker = hit.attacker;
                p.bash = hit.bash;
            }
            return;
        }
        float baseline = Health(victim);
        if (auto s = g_healthSample.find(hit.victim); s != g_healthSample.end() && Clock::now() - s->second.second < 1500ms) {
            baseline = std::max(baseline, s->second.first);
        }
        const auto id = hit.victim;
        g_pending[id] = { std::move(hit), baseline };
        Scheduler::Get().After(350ms, [id]() { EvaluateHit(id); });
    }

    // --- healing ----------------------------------------------------------------------------
    std::unordered_map<RE::FormID, Clock::time_point> g_lastHealAt;

    // Healing magic or a potion: light and medium wounds close, severe ones get treated.
    void HealByMagic(RE::Actor* actor, const std::string& how, RE::Actor* healer = nullptr, bool fromPage = false)
    {
        auto it = g_wounds.find(actor->GetFormID());
        if (it == g_wounds.end() || it->second.wounds.empty()) {
            return;
        }
        auto& wounds = it->second.wounds;
        int closed = 0;
        int closedMedium = 0;
        std::vector<std::string> treated;
        std::vector<std::string> closedText;
        for (auto w = wounds.begin(); w != wounds.end();) {
            if (w->severity < 3) {
                closedMedium += w->severity == 2 ? 1 : 0;
                ++closed;
                closedText.push_back(std::format("{} on the {}", WoundLabel(*w), RegionLabel(w->region)));
                w = wounds.erase(w);
                continue;
            }
            if (!w->treated) {
                w->treated = true;
                treated.push_back(std::format("{} on the {}", WoundLabel(*w), RegionLabel(w->region)));
            }
            ++w;
        }
        if (closed == 0 && treated.empty()) {
            return;
        }
        g_statHealedMagic += closed + static_cast<int>(treated.size());
        logger::info("{} healed by {}: {} wound(s) closed, {} severe wound(s) treated", ActorName(actor), how, closed, treated.size());
        if (g_settings.notifications) {
            Notify(treated.empty() ? std::format("{}: wounds healed", DisplayName(actor))
                                   : std::format("{}: wounds treated, rest in a bed to heal fully", DisplayName(actor)),
                true);
        }
        if (closedMedium > 0 || !treated.empty()) {
            const auto name = ActorName(actor);
            std::string sentence = std::format("{} wounds were healed with {}.", Possessive(name), how);
            if (!treated.empty()) {
                std::string list;
                for (size_t i = 0; i < treated.size(); ++i) {
                    list += (i == 0 ? "" : (i + 1 == treated.size() ? " and " : ", ")) + treated[i];
                }
                sentence += std::format(" The {} closed only partly and need a night's rest in a bed.", list);
            }
            LogToChim(actor->GetFormID(), name, "treated", treated.empty() ? 2 : 3, sentence);
        }
        OverlaysChanged(actor->GetFormID());
        if (!fromPage && (closedMedium > 0 || !treated.empty())) {
            ReactToHeal(actor, healer, how, closedText, treated);
        }
    }

    bool IsRestoreHealth(const RE::EffectSetting* mgef)
    {
        return mgef && mgef->GetArchetype() == RE::EffectArchetypes::ArchetypeID::kValueModifier &&
               mgef->data.primaryAV == RE::ActorValue::kHealth && !mgef->IsDetrimental() && !mgef->IsHostile();
    }

    float RestoreAmount(RE::MagicItem* item, const RE::EffectSetting* only = nullptr)
    {
        float amount = 0.0f;
        if (!item) {
            return amount;
        }
        for (auto* effect : item->effects) {
            if (effect && IsRestoreHealth(effect->baseEffect) && (!only || effect->baseEffect == only)) {
                amount = std::max(amount, effect->effectItem.magnitude * std::max(1.0f, static_cast<float>(effect->effectItem.duration)));
            }
        }
        return amount;
    }

    // A restore-health effect landed on a tracked actor (spells; potions are handled by OnPotion).
    void OnHealEffect(RE::FormID targetId, RE::FormID mgefId, RE::ActorHandle casterHandle)
    {
        auto actor = LookupActor(targetId);
        auto mgef = RE::TESForm::LookupByID<RE::EffectSetting>(mgefId);
        if (!actor || !IsRestoreHealth(mgef) || !g_wounds.contains(targetId) || g_wounds[targetId].wounds.empty()) {
            return;
        }
        bool accept = false;
        bool found = false;
        if (auto* list = actor->GetMagicTarget() ? actor->GetMagicTarget()->GetActiveEffectList() : nullptr) {
            for (auto* ae : *list) {
                if (!ae || ae->GetBaseObject() != mgef || !ae->spell) {
                    continue;
                }
                found = true;
                auto* spell = ae->spell;
                if (spell->As<RE::AlchemyItem>() || spell->IsFood()) {
                    return;  // potions and food: OnPotion decides
                }
                const auto casting = spell->GetCastingType();
                if (casting == RE::MagicSystem::CastingType::kConstantEffect) {
                    continue;  // regeneration enchantments and abilities never heal wounds
                }
                if (casting == RE::MagicSystem::CastingType::kConcentration ||
                    ae->magnitude * std::max(1.0f, ae->duration) >= g_settings.healMinAmount) {
                    accept = true;
                }
            }
        }
        if (!found) {
            // Instant spell: its effect is already gone; look at what the caster has equipped.
            auto casterPtr = casterHandle.get();
            if (auto caster = casterPtr.get()) {
                for (bool left : { false, true }) {
                    auto spell = caster->GetEquippedObject(left) ? caster->GetEquippedObject(left)->As<RE::SpellItem>() : nullptr;
                    if (spell && RestoreAmount(spell, mgef) >= g_settings.healMinAmount) {
                        accept = true;
                    }
                }
            }
        }
        if (!accept) {
            return;
        }
        const auto now = Clock::now();
        if (auto last = g_lastHealAt.find(targetId); last != g_lastHealAt.end() && now - last->second < 2s) {
            return;
        }
        g_lastHealAt[targetId] = now;
        auto healerPtr = casterHandle.get();
        HealByMagic(actor, "healing magic", healerPtr.get());
    }

    void OnPotion(RE::FormID actorId, RE::FormID itemId)
    {
        auto actor = LookupActor(actorId);
        auto potion = RE::TESForm::LookupByID<RE::AlchemyItem>(itemId);
        if (!actor || !potion || potion->IsFood() || potion->IsPoison() || !IsTracked(actor)) {
            return;
        }
        if (RestoreAmount(potion) >= g_settings.healMinAmount) {
            HealByMagic(actor, "a healing potion", actor);
        }
    }

    // --- time and sleep ---------------------------------------------------------------------
    void HealByTime()
    {
        const float now = GameDays();
        for (auto& [id, entry] : g_wounds) {
            const auto before = entry.wounds.size();
            std::erase_if(entry.wounds, [&](const Wound& w) { return w.due > 0.0f && now >= w.due; });
            const auto healed = before - entry.wounds.size();
            if (healed > 0) {
                g_statHealedTime += static_cast<int>(healed);
                logger::info("{}: {} wound(s) healed with time", entry.name, healed);
                OverlaysChanged(id);
            }
        }
    }

    float g_sleepStartDays{-1.0f};

    void OnSleepStart()
    {
        g_sleepStartDays = GameDays();
    }

    void OnSleepStop()
    {
        if (g_sleepStartDays < 0.0f) {
            return;
        }
        const float hours = (GameDays() - g_sleepStartDays) * 24.0f;
        g_sleepStartDays = -1.0f;
        HealByTime();
        if (hours + 0.01f < g_settings.minSleepHours) {
            logger::info("Slept {:.1f} h, less than {:.0f} h: no rest healing", hours, g_settings.minSleepHours);
            return;
        }
        auto player = RE::PlayerCharacter::GetSingleton();
        int total = 0;
        for (auto& [id, entry] : g_wounds) {
            // The party rests together: the player and followers who are here.
            if (!(player && id == player->GetFormID()) && !g_tracked.contains(id)) {
                continue;
            }
            std::vector<std::string> healed;
            std::erase_if(entry.wounds, [&](const Wound& w) {
                if (w.severity >= 3 && w.treated) {
                    healed.push_back(std::format("{} on the {}", WoundLabel(w), RegionLabel(w.region)));
                    return true;
                }
                return false;
            });
            if (healed.empty()) {
                continue;
            }
            total += static_cast<int>(healed.size());
            g_statHealedRest += static_cast<int>(healed.size());
            std::string list;
            for (size_t i = 0; i < healed.size(); ++i) {
                list += (i == 0 ? "" : (i + 1 == healed.size() ? " and " : ", ")) + healed[i];
            }
            logger::info("{} rested: {} healed", entry.name, list);
            LogToChim(id, entry.name, "rested", 3, std::format("After a good rest in a bed, {} {} has healed.", Possessive(entry.name), list));
            OverlaysChanged(id);
        }
        if (total > 0 && g_settings.notifications) {
            Notify(std::format("rested, {} treated wound(s) healed", total), true);
        }
    }

    void OnActorDeath(RE::FormID id)
    {
        auto actor = LookupActor(id);
        if (!actor || actor->IsPlayerRef()) {
            return;
        }
        if (auto it = g_wounds.find(id); it != g_wounds.end()) {
            g_wounds.erase(it);
            g_stateDirty = true;
            ApplyAnimKeywords(actor);
        }
    }

    // --- page commands ------------------------------------------------------------------------
    void FullHeal(RE::FormID id)
    {
        if (auto it = g_wounds.find(id); it != g_wounds.end() && !it->second.wounds.empty()) {
            it->second.wounds.clear();
            OverlaysChanged(id);
        }
    }

    void ExecuteCommand(const std::string& action, const std::string& actorHex, const std::string& key)
    {
        RE::FormID id = 0;
        try {
            id = actorHex.empty() ? 0 : static_cast<RE::FormID>(std::stoul(actorHex, nullptr, 16));
        } catch (...) {
            id = 0;
        }
        logger::info("Command from the plugin page: {} {:08X} {}", action, id, key);
        if (action == "heal") {
            FullHeal(id);
        } else if (action == "treat") {
            if (auto actor = LookupActor(id)) {
                HealByMagic(actor, "healing magic", nullptr, true);
            }
        } else if (action == "remove") {
            if (auto it = g_wounds.find(id); it != g_wounds.end()) {
                std::erase_if(it->second.wounds, [&](const Wound& w) { return WoundKey(w) == key; });
                OverlaysChanged(id);
            }
        } else if (action == "heal_all" || action == "reset") {
            std::vector<RE::FormID> ids;
            for (auto& [wid, entry] : g_wounds) {
                ids.push_back(wid);
            }
            for (auto wid : ids) {
                FullHeal(wid);
            }
            if (action == "reset") {
                g_wounds.clear();
                g_stateDirty = true;
                Notify("all wounds and wound overlays removed", true);
            }
        }
    }
}

// ========================================================================================
// Periodic work (game thread)
// ========================================================================================
namespace
{
    std::atomic<bool> g_tickStarted{false};
    int g_tickCount{0};

    void RefreshAllOverlays(bool force)
    {
        std::set<RE::FormID> ids(g_tracked.begin(), g_tracked.end());
        for (auto& [id, entry] : g_wounds) {
            ids.insert(id);
        }
        ids.insert(g_painted.begin(), g_painted.end());
        for (auto id : ids) {
            if (force) {
                g_overlayState[id].applied = false;
            }
            if (auto actor = LookupActor(id)) {
                RequestOverlays(actor);
                ApplyAnimKeywords(actor);  // cheap: only changes keywords when the wanted set differs
            }
        }
    }

    void Tick()
    {
        Scheduler::Get().After(250ms, []() { Tick(); });
        if (!g_gameReady) {
            return;
        }
        const auto now = Clock::now();
        for (auto id : g_tracked) {
            if (g_pending.contains(id)) {
                continue;
            }
            if (auto actor = LookupActor(id); actor && actor->Is3DLoaded() && !actor->IsDead()) {
                g_healthSample[id] = { Health(actor), now };
            }
        }
        if (g_animReady) {
            for (auto& [id, entry] : g_wounds) {
                if (!entry.wounds.empty() || g_animPhase.contains(id)) {
                    if (auto actor = LookupActor(id)) {
                        ApplyAnimKeywords(actor);
                    }
                }
            }
        }
        if (++g_tickCount % 8 != 0) {
            return;
        }
        RefreshTracked();
        WatchFight();
        HealByTime();
        RefreshAllOverlays(false);  // cheap unless an actor's 3D was reloaded or its wounds changed
    }
}

// ========================================================================================
// Event sinks: forward to the game thread
// ========================================================================================
namespace
{
    class HitSink : public RE::BSTEventSink<RE::TESHitEvent>
    {
    public:
        static HitSink* Get()
        {
            static HitSink instance;
            return &instance;
        }

        RE::BSEventNotifyControl ProcessEvent(const RE::TESHitEvent* a_event, RE::BSTEventSource<RE::TESHitEvent>*) override
        {
            if (!a_event || !a_event->target || !g_settings.enabled) {
                return RE::BSEventNotifyControl::kContinue;
            }
            auto target = a_event->target->As<RE::Actor>();
            if (!target) {
                return RE::BSEventNotifyControl::kContinue;
            }
            if (!target->IsPlayerRef() && !IsFollower(target)) {
                return RE::BSEventNotifyControl::kContinue;  // only the player and followers get wounds
            }
            auto cause = a_event->cause ? a_event->cause->As<RE::Actor>() : nullptr;
            if (cause == target) {
                return RE::BSEventNotifyControl::kContinue;
            }
            HitInfo hit;
            hit.victim = target->GetFormID();
            if (cause) {
                hit.attacker = cause->GetHandle();
            }
            hit.source = a_event->source;
            hit.power = a_event->flags.any(RE::TESHitEvent::Flag::kPowerAttack);
            hit.sneak = a_event->flags.any(RE::TESHitEvent::Flag::kSneakAttack);
            hit.bash = a_event->flags.any(RE::TESHitEvent::Flag::kBashAttack);
            hit.blocked = a_event->flags.any(RE::TESHitEvent::Flag::kHitBlocked);
            RunOnGameThread([hit]() { OnHit(hit); });
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    class MagicSink : public RE::BSTEventSink<RE::TESMagicEffectApplyEvent>
    {
    public:
        static MagicSink* Get()
        {
            static MagicSink instance;
            return &instance;
        }

        RE::BSEventNotifyControl ProcessEvent(const RE::TESMagicEffectApplyEvent* a_event, RE::BSTEventSource<RE::TESMagicEffectApplyEvent>*) override
        {
            if (!a_event || !a_event->target || !g_settings.enabled) {
                return RE::BSEventNotifyControl::kContinue;
            }
            auto target = a_event->target->As<RE::Actor>();
            if (!target) {
                return RE::BSEventNotifyControl::kContinue;
            }
            const auto mgefId = a_event->magicEffect;
            if (!IsRestoreHealth(RE::TESForm::LookupByID<RE::EffectSetting>(mgefId))) {
                return RE::BSEventNotifyControl::kContinue;
            }
            const auto targetId = target->GetFormID();
            RE::ActorHandle caster;
            if (auto c = a_event->caster ? a_event->caster->As<RE::Actor>() : nullptr) {
                caster = c->GetHandle();
            }
            Scheduler::Get().After(100ms, [targetId, mgefId, caster]() { OnHealEffect(targetId, mgefId, caster); });
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    class EquipSink : public RE::BSTEventSink<RE::TESEquipEvent>
    {
    public:
        static EquipSink* Get()
        {
            static EquipSink instance;
            return &instance;
        }

        RE::BSEventNotifyControl ProcessEvent(const RE::TESEquipEvent* a_event, RE::BSTEventSource<RE::TESEquipEvent>*) override
        {
            if (!a_event || !a_event->actor || !a_event->equipped || !g_settings.enabled) {
                return RE::BSEventNotifyControl::kContinue;
            }
            auto actor = a_event->actor->As<RE::Actor>();
            if (!actor) {
                return RE::BSEventNotifyControl::kContinue;
            }
            const auto itemId = a_event->baseObject;
            if (!RE::TESForm::LookupByID<RE::AlchemyItem>(itemId)) {
                return RE::BSEventNotifyControl::kContinue;
            }
            const auto actorId = actor->GetFormID();
            RunOnGameThread([actorId, itemId]() { OnPotion(actorId, itemId); });
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    class SleepStartSink : public RE::BSTEventSink<RE::TESSleepStartEvent>
    {
    public:
        static SleepStartSink* Get()
        {
            static SleepStartSink instance;
            return &instance;
        }

        RE::BSEventNotifyControl ProcessEvent(const RE::TESSleepStartEvent*, RE::BSTEventSource<RE::TESSleepStartEvent>*) override
        {
            RunOnGameThread([]() { OnSleepStart(); });
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    class SleepStopSink : public RE::BSTEventSink<RE::TESSleepStopEvent>
    {
    public:
        static SleepStopSink* Get()
        {
            static SleepStopSink instance;
            return &instance;
        }

        RE::BSEventNotifyControl ProcessEvent(const RE::TESSleepStopEvent*, RE::BSTEventSource<RE::TESSleepStopEvent>*) override
        {
            RunOnGameThread([]() { OnSleepStop(); });
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    class DeathSink : public RE::BSTEventSink<RE::TESDeathEvent>
    {
    public:
        static DeathSink* Get()
        {
            static DeathSink instance;
            return &instance;
        }

        RE::BSEventNotifyControl ProcessEvent(const RE::TESDeathEvent* a_event, RE::BSTEventSource<RE::TESDeathEvent>*) override
        {
            if (!a_event || !a_event->actorDying || !a_event->dead) {
                return RE::BSEventNotifyControl::kContinue;
            }
            const auto id = a_event->actorDying->GetFormID();
            RunOnGameThread([id]() { OnActorDeath(id); });
            return RE::BSEventNotifyControl::kContinue;
        }
    };
}

// ========================================================================================
// CHIM sync: settings + page commands in (CHIM_API pushes), status + wounds + log tail out (callRoute)
// ========================================================================================
namespace
{
    // Reads the chim-injury-framework settings CHIM sent; the INI values are the defaults. Game thread.
    void ApplyChimSettings()
    {
        if (!ChimReady()) {
            return;
        }
        Settings s = g_iniSettings;
        s.enabled = SettingBool("enabled", s.enabled);
        s.debug = SettingBool("debug", s.debug);
        s.trackPlayer = SettingBool("track_player", s.trackPlayer);
        s.trackFollowers = SettingBool("track_followers", s.trackFollowers);
        s.showOverlays = SettingBool("show_overlays", s.showOverlays);
        s.showOnPlayer = SettingBool("show_on_player", s.showOnPlayer);
        s.notifications = SettingBool("notifications", s.notifications);
        s.notifyMinSeverity = SettingInt("notify_min_severity", s.notifyMinSeverity, true);
        s.logToChim = SettingBool("log_to_chim", s.logToChim);
        s.reactions = SettingBool("reactions", s.reactions);
        s.logMinSeverity = SettingInt("log_min_severity", s.logMinSeverity, true);
        s.minDamagePct = SettingFloat("min_damage_pct", s.minDamagePct);
        s.mediumDamagePct = SettingFloat("medium_damage_pct", s.mediumDamagePct);
        s.severeDamagePct = SettingFloat("severe_damage_pct", s.severeDamagePct);
        s.maxWounds = SettingInt("max_wounds", s.maxWounds);
        s.lightHealDays = SettingFloat("light_heal_days", s.lightHealDays);
        s.mediumHealDays = SettingFloat("medium_heal_days", s.mediumHealDays);
        s.healMinAmount = SettingFloat("heal_min_amount", s.healMinAmount);
        s.minSleepHours = SettingFloat("min_sleep_hours", s.minSleepHours);
        s.overlayStrength = SettingInt("overlay_strength", s.overlayStrength);
        s.animations = SettingBool("animations", s.animations);
        s.animMinSeverity = SettingInt("anim_min_severity", s.animMinSeverity, true);
        s.animEpisodes = SettingBool("anim_episodes", s.animEpisodes);
        s.animOnMin = SettingFloat("anim_on_min_seconds", s.animOnMin);
        s.animOnMax = SettingFloat("anim_on_max_seconds", s.animOnMax);
        s.animOffMin = SettingFloat("anim_off_min_seconds", s.animOffMin);
        s.animOffMax = SettingFloat("anim_off_max_seconds", s.animOffMax);
        ClampSettings(s);
        const bool debugChanged = s.debug != g_settings.debug;
        const bool visualsChanged = s.showOverlays != g_settings.showOverlays || s.showOnPlayer != g_settings.showOnPlayer ||
                                    s.overlayStrength != g_settings.overlayStrength || s.enabled != g_settings.enabled;
        g_settings = s;
        if (debugChanged) {
            ApplyLogLevel();
            logger::info("Debug mode {}", s.debug ? "on" : "off");
        }
        if (visualsChanged && g_gameReady) {
            RefreshAllOverlays(false);
        }
    }

    // A page command from the Injuries page: mod event "command", json {"str_arg": "<command JSON>", "num_arg": <id>},
    // the command {"id", "action", "actor", "key"}. Each id runs once. Game thread.
    std::set<std::uint64_t> g_doneCommands;

    void OnCommandPush(const std::string& json)
    {
        std::string command = JsonField(json, "str_arg").value_or("");
        if (!JsonField(command, "action")) {
            command = json;  // the command object itself
        }
        const auto action = JsonField(command, "action").value_or("");
        std::uint64_t id = 0;
        try {
            id = std::stoull(JsonField(command, "id").value_or(JsonField(json, "num_arg").value_or("0")));
        } catch (...) {
            id = 0;
        }
        if (action.empty() || id == 0) {
            logger::warn("Page command without action or id ignored: {}", CutUtf8(json, 300));
            return;
        }
        if (!g_gameReady) {
            logger::info("Page command {} ({}) ignored: no save loaded", id, action);
            return;
        }
        if (!g_doneCommands.insert(id).second) {
            return;
        }
        if (g_doneCommands.size() > 500) {
            g_doneCommands.erase(g_doneCommands.begin());
        }
        g_lastCommand = std::max(g_lastCommand, id);
        ExecuteCommand(action, JsonField(command, "actor").value_or(""), JsonField(command, "key").value_or(""));
    }

    std::string BuildStateJson()
    {
        const float now = GameDays();
        auto player = RE::PlayerCharacter::GetSingleton();
        std::set<RE::FormID> ids(g_tracked.begin(), g_tracked.end());
        for (auto& [id, entry] : g_wounds) {
            if (!entry.wounds.empty()) {
                ids.insert(id);
            }
        }
        std::string actors;
        for (auto id : ids) {
            auto actor = LookupActor(id);
            auto it = g_wounds.find(id);
            const std::string name = it != g_wounds.end() ? it->second.name : ActorName(actor);
            const bool isPlayer = player && id == player->GetFormID();
            std::string wounds;
            if (it != g_wounds.end()) {
                for (auto& w : it->second.wounds) {
                    if (!wounds.empty()) {
                        wounds += ",";
                    }
                    wounds += std::format(
                        "{{\"key\":\"{}\",\"region\":\"{}\",\"type\":\"{}\",\"severity\":{},\"treated\":{},\"arrow\":{},"
                        "\"age_days\":{:.3f},\"heals_in_days\":{:.3f},\"label\":\"{}\",\"by\":\"{}\",\"with\":\"{}\"}}",
                        WoundKey(w), RegionKey(w.region), TypeKey(w.type), w.severity, w.treated, w.arrow, std::max(0.0f, now - w.created),
                        w.due > 0.0f ? std::max(0.0f, w.due - now) : -1.0f, JsonEscape(WoundLabel(w)), JsonEscape(w.by), JsonEscape(w.with));
                }
            }
            const auto& ov = g_overlayState[id];
            if (!actors.empty()) {
                actors += ",";
            }
            actors += std::format(
                "{{\"id\":\"{:08X}\",\"name\":\"{}\",\"player\":{},\"female\":{},\"follower\":{},\"loaded\":{},"
                "\"overlays_shown\":{},\"overlays_wanted\":{},\"wounds\":[{}]}}",
                id, JsonEscape(name), isPlayer, actor ? IsFemale(actor) : false, !isPlayer && g_tracked.contains(id),
                actor ? actor->Is3DLoaded() : false, ov.shown, ov.wanted, wounds);
        }
        return std::format("{{\"game_days\":{:.4f},\"player_name\":\"{}\",\"actors\":[{}]}}", now,
            JsonEscape(player ? ActorName(player) : std::string()), actors);
    }

    // The status route takes at most 64 KiB; the report stays below this, the log tail filling what the state leaves.
    constexpr size_t kMaxStatusBytes = 60 * 1024;

    std::string BuildStatusJson()
    {
        std::string lastError;
        {
            std::lock_guard lock(g_lastErrorMutex);
            lastError = g_lastError;
        }
        int woundCount = 0;
        for (auto& [id, entry] : g_wounds) {
            woundCount += static_cast<int>(entry.wounds.size());
        }
        const auto runtime = REL::Module::get().version().string(".");
        std::string state = g_gameReady ? BuildStateJson() : std::string("null");
        g_stateDirty = false;
        const auto head = [&](const std::string& stateJson) {
            return std::format(
                "{{\"plugin\":\"{}\",\"version\":\"{}\",\"game_version\":\"{}\",\"chim_api_level\":{},\"game_loaded\":{},"
                "\"racemenu_loaded\":{},\"racemenu_version\":\"{}\",\"overlay_slots\":{},\"overlay_player_only\":{},\"overlay_slots_short\":{},\"anim_plugin\":{},\"anim_actors\":{},\"reactions_spoken\":{},\"painted_actors\":{},"
                "\"enabled\":{},\"debug\":{},\"tracked\":{},\"wounds\":{},\"hits_seen\":{},\"wounds_made\":{},\"healed_magic\":{},"
                "\"healed_rest\":{},\"healed_time\":{},\"logged_to_chim\":{},\"overlays_applied\":{},\"failures\":{},\"cmd_done\":{},"
                "\"last_error\":\"{}\",\"state\":{},\"log_lines\":[",
                kPluginId, kPluginVersion, JsonEscape(runtime), g_chim ? g_chim->level : 0u, g_gameReady,
                g_overlay.skeeLoaded, JsonEscape(g_overlay.skeeVersion), g_overlay.numOverlays, g_overlay.playerOnly, g_overlaySlotsShort.load(), g_animReady, g_animApplied.size(), g_statReactions.load(), g_painted.size(),
                g_settings.enabled, g_settings.debug, g_tracked.size(), woundCount, g_statHits.load(), g_statWounds.load(),
                g_statHealedMagic.load(), g_statHealedRest.load(), g_statHealedTime.load(), g_statLogged.load(), g_statOverlayApplied.load(),
                g_statFailures.load(), g_lastCommand, JsonEscape(lastError), stateJson);
        };
        std::string json = head(state);
        if (json.size() > kMaxStatusBytes) {
            logger::warn("Wound report of {} bytes is too large for one status report; sent without the wounds", state.size());
            g_stateDirty = true;
            json = head("null");
        }
        std::vector<std::string> fresh;
        if (g_logTail) {
            std::lock_guard lock(g_logSentMutex);
            for (auto& line : g_logTail->last_formatted()) {
                auto trimmed = Trim(line);
                if (!trimmed.empty() && !g_logSent.contains(trimmed)) {
                    fresh.push_back(trimmed);
                }
            }
        }
        bool first = true;
        for (auto& line : fresh) {
            auto entry = "\"" + JsonEscape(CutUtf8(line, 500)) + "\"";
            if (json.size() + entry.size() + 3 > kMaxStatusBytes) {
                break;  // the rest goes with the next report
            }
            json += (first ? "" : ",") + entry;
            first = false;
        }
        return json + "]}";
    }

    void MarkLinesSent(const std::string& json)
    {
        if (!g_logTail) {
            return;
        }
        std::lock_guard lock(g_logSentMutex);
        for (auto& line : g_logTail->last_formatted()) {
            auto trimmed = Trim(line);
            if (json.find(JsonEscape(CutUtf8(trimmed, 500))) != std::string::npos) {
                g_logSent.insert(trimmed);
            }
        }
        if (g_logSent.size() > 2000) {
            g_logSent.clear();
            for (auto& line : g_logTail->last_formatted()) {
                g_logSent.insert(Trim(line));
            }
        }
    }

    std::atomic<bool> g_statusInFlight{false};
    std::chrono::steady_clock::time_point g_lastStatus{};

    // Answer of the status route, on the game thread. context is the JSON that was sent.
    void OnStatusAnswer(int httpStatus, int routeStatus, const char* body, void* context)
    {
        std::unique_ptr<std::string> json(static_cast<std::string*>(context));
        g_statusInFlight = false;
        const bool ok = httpStatus == 200 && routeStatus == 200;
        if (ok) {
            MarkLinesSent(*json);
        } else {
            g_stateDirty = true;  // send the wounds again with the next report
        }
        if (ok != g_serverReachable.exchange(ok)) {
            if (ok) {
                logger::info("{} server plugin reachable through CHIM", kPluginId);
            } else {
                logger::info("{} server plugin did not take the status report (HTTP {}, route {}): {}", kPluginId, httpStatus, routeStatus,
                    CutUtf8(body ? body : "", 200));
            }
        }
    }

    // Sends the status, the wounds and new log lines to the server half (CHIM_API callRoute). Game thread.
    void SendStatus()
    {
        if (!ChimReady() || g_statusInFlight.exchange(true)) {
            return;
        }
        g_lastStatus = std::chrono::steady_clock::now();
        auto json = std::make_unique<std::string>(BuildStatusJson());
        if (g_chim->callRoute(kPluginId, "POST", "status", "", json->c_str(), OnStatusAnswer, json.get())) {
            json.release();  // OnStatusAnswer owns it now
        } else {
            g_statusInFlight = false;
            g_stateDirty = true;
        }
    }

    // Every second: a report every 15 s, or within 2 s after the wounds changed; settings are read again with each one.
    void StatusLoop()
    {
        const auto since = std::chrono::steady_clock::now() - g_lastStatus;
        if (since >= 15s || (g_stateDirty && since >= 2s)) {
            ApplyChimSettings();
            SendStatus();
        }
        Scheduler::Get().After(1s, []() { StatusLoop(); });
    }
}

// ========================================================================================
// Save game (SKSE co-save): wounds belong to the save, so loading an older save restores them.
// ========================================================================================
namespace
{
    void WriteString(SKSE::SerializationInterface* intfc, const std::string& s)
    {
        const auto len = static_cast<std::uint16_t>(std::min<size_t>(s.size(), 200));
        intfc->WriteRecordData(len);
        if (len > 0) {
            intfc->WriteRecordData(s.data(), len);
        }
    }

    bool ReadString(SKSE::SerializationInterface* intfc, std::string& out)
    {
        std::uint16_t len = 0;
        if (intfc->ReadRecordData(len) != sizeof(len)) {
            return false;
        }
        out.assign(len, '\0');
        return len == 0 || intfc->ReadRecordData(out.data(), len) == len;
    }

    void SavePainted(SKSE::SerializationInterface* intfc)
    {
        if (!intfc->OpenRecord(kRecordPainted, 1)) {
            return;
        }
        const auto count = static_cast<std::uint32_t>(g_painted.size());
        intfc->WriteRecordData(count);
        for (auto id : g_painted) {
            intfc->WriteRecordData(id);
        }
    }

    void LoadPainted(SKSE::SerializationInterface* intfc)
    {
        std::uint32_t count = 0;
        if (intfc->ReadRecordData(count) != sizeof(count)) {
            return;
        }
        for (std::uint32_t i = 0; i < count && i < 100000; ++i) {
            RE::FormID oldId = 0;
            RE::FormID newId = 0;
            if (intfc->ReadRecordData(oldId) != sizeof(oldId)) {
                return;
            }
            if (intfc->ResolveFormID(oldId, newId)) {
                g_painted.insert(newId);
            }
        }
    }

    void OnSave(SKSE::SerializationInterface* intfc)
    {
        SavePainted(intfc);
        if (!intfc->OpenRecord(kRecordWounds, kRecordVersion)) {
            logger::error("Could not write wounds to the save");
            return;
        }
        std::uint32_t count = 0;
        for (auto& [id, entry] : g_wounds) {
            count += entry.wounds.empty() ? 0 : 1;
        }
        intfc->WriteRecordData(count);
        for (auto& [id, entry] : g_wounds) {
            if (entry.wounds.empty()) {
                continue;
            }
            intfc->WriteRecordData(id);
            const auto n = static_cast<std::uint8_t>(std::min<size_t>(entry.wounds.size(), 12));
            intfc->WriteRecordData(n);
            for (std::uint8_t k = 0; k < n; ++k) {
                const auto& w = entry.wounds[k];
                const std::uint8_t region = static_cast<std::uint8_t>(w.region);
                const std::uint8_t type = static_cast<std::uint8_t>(w.type);
                const std::uint8_t flags = (w.treated ? 1 : 0) | (w.arrow ? 2 : 0);
                intfc->WriteRecordData(region);
                intfc->WriteRecordData(type);
                intfc->WriteRecordData(w.severity);
                intfc->WriteRecordData(flags);
                intfc->WriteRecordData(w.created);
                intfc->WriteRecordData(w.due);
                WriteString(intfc, w.by);
                WriteString(intfc, w.with);
            }
        }
        logger::info("Saved wounds of {} actor(s)", count);
    }

    void OnRevert(SKSE::SerializationInterface*)
    {
        ClearAnimKeywords();  // base forms keep runtime keywords until the game closes
        g_animPhase.clear();
        g_fightNotes.clear();
        g_painted.clear();
        g_playerInCombat = false;
        ++g_fightGeneration;
        g_wounds.clear();
        g_pending.clear();
        g_healthSample.clear();
        g_lastWoundAt.clear();
        g_lastHealAt.clear();
        g_overlayState.clear();
        g_tracked.clear();
        g_sleepStartDays = -1.0f;
        g_stateDirty = true;
    }

    void OnLoad(SKSE::SerializationInterface* intfc)
    {
        std::uint32_t type = 0;
        std::uint32_t version = 0;
        std::uint32_t length = 0;
        while (intfc->GetNextRecordInfo(type, version, length)) {
            if (type == kRecordPainted && version == 1) {
                LoadPainted(intfc);
                continue;
            }
            if (type != kRecordWounds || version != kRecordVersion) {
                logger::warn("Unknown save record {:08X} v{} skipped", type, version);
                continue;
            }
            std::uint32_t count = 0;
            if (intfc->ReadRecordData(count) != sizeof(count)) {
                return;
            }
            int loaded = 0;
            for (std::uint32_t a = 0; a < count; ++a) {
                RE::FormID oldId = 0;
                std::uint8_t n = 0;
                if (intfc->ReadRecordData(oldId) != sizeof(oldId) || intfc->ReadRecordData(n) != sizeof(n)) {
                    return;
                }
                std::vector<Wound> wounds;
                for (std::uint8_t k = 0; k < n; ++k) {
                    Wound w;
                    std::uint8_t region = 0, wtype = 0, flags = 0;
                    intfc->ReadRecordData(region);
                    intfc->ReadRecordData(wtype);
                    intfc->ReadRecordData(w.severity);
                    intfc->ReadRecordData(flags);
                    intfc->ReadRecordData(w.created);
                    intfc->ReadRecordData(w.due);
                    if (!ReadString(intfc, w.by) || !ReadString(intfc, w.with)) {
                        return;
                    }
                    if (region >= static_cast<std::uint8_t>(Region::kTotal) || wtype >= static_cast<std::uint8_t>(WType::kTotal)) {
                        continue;
                    }
                    w.region = static_cast<Region>(region);
                    w.type = static_cast<WType>(wtype);
                    w.severity = std::clamp<std::uint8_t>(w.severity, 1, 3);
                    w.treated = (flags & 1) != 0;
                    w.arrow = (flags & 2) != 0;
                    wounds.push_back(std::move(w));
                }
                RE::FormID newId = 0;
                if (!intfc->ResolveFormID(oldId, newId)) {
                    continue;
                }
                auto actor = LookupActor(newId);
                if (!actor || wounds.empty()) {
                    continue;
                }
                auto& entry = Entry(actor);
                entry.wounds = std::move(wounds);
                ++loaded;
            }
            logger::info("Loaded wounds of {} actor(s) from the save", loaded);
        }
    }
}

// ========================================================================================
// SKSE entry
// ========================================================================================
namespace
{
    void AnnounceActivation()
    {
        if (!g_chim) {
            Notify("activated, but CHIM is not loaded: wounds are tracked with the CHIMInjury.ini settings and not sent to CHIM", true);
            logger::warn("CHIM (chim.dll) did not send its API; nothing reaches CHIM");
            return;
        }
        ApplyChimSettings();
        const int state = PluginState();
        if (state != 1 && state != 2) {
            Notify(std::format("activated, but the CHIM plugin {} is {}", kPluginId, PluginStateText(state)), true);
            logger::info("CHIM plugin {} is {}", kPluginId, PluginStateText(state));
        }
        if (!g_settings.enabled) {
            Notify("disabled", true);
            return;
        }
        if (state == 1 || state == 2) {
            Notify(g_overlay.skeeLoaded ? "activated" : "activated (RaceMenu not found: wounds are not drawn on the body)", true);
        }
        logger::info("Activated for this session (tracking player={}, followers={}, CHIM plugin {})", g_settings.trackPlayer, g_settings.trackFollowers,
            PluginStateText(state));
        SendStatus();
    }

    void OnGameReady()
    {
        g_gameReady = true;
        RefreshTracked();
        Scheduler::Get().After(3000ms, []() {
            AnnounceActivation();
            RefreshAllOverlays(true);
        });
    }

    // Pushes from CHIM for chim-injury-framework, on the game thread: a settings save in CHIM, or a page command.
    void OnChimPush(ChimApi::PushKind kind, const char* name, const char* json, void*)
    {
        if (kind != ChimApi::PushKind::MOD_EVENT || !name) {
            return;
        }
        const std::string_view event(name);
        if (event == "SettingsChanged") {
            ApplyChimSettings();
            logger::info("Settings changed in CHIM");
        } else if (event == "command") {
            OnCommandPush(json ? json : "");
        }
    }

    // Takes the CHIM_API table chim.dll sends at kPostPostLoad.
    void OnChimMessage(SKSE::MessagingInterface::Message* message)
    {
        if (!message || message->type != ChimApi::MESSAGE_INTERFACE || !message->data ||
            message->dataLen < offsetof(ChimApi::ChimApiV1, pluginSettingInt)) {
            return;
        }
        g_chim = static_cast<const ChimApi::ChimApiV1*>(message->data);
        if (!g_chim->addPushListener(kPluginId, OnChimPush, nullptr)) {
            logger::warn("CHIM refused the push listener: page commands do not reach the game, settings apply within 15 s");
        }
        logger::info("CHIM_API level {} found", g_chim->level);
    }

    void OnMessage(SKSE::MessagingInterface::Message* message)
    {
        switch (message->type) {
        case SKSE::MessagingInterface::kPostLoad:
            if (auto messaging = SKSE::GetMessagingInterface()) {
                messaging->RegisterListener(ChimApi::SENDER_CHIM, OnChimMessage);
            }
            break;
        case SKSE::MessagingInterface::kDataLoaded:
            DetectOverlays();
            DetectAnimKeywords();
            if (auto holder = RE::ScriptEventSourceHolder::GetSingleton()) {
                holder->AddEventSink<RE::TESHitEvent>(HitSink::Get());
                holder->AddEventSink<RE::TESMagicEffectApplyEvent>(MagicSink::Get());
                holder->AddEventSink<RE::TESEquipEvent>(EquipSink::Get());
                holder->AddEventSink<RE::TESSleepStartEvent>(SleepStartSink::Get());
                holder->AddEventSink<RE::TESSleepStopEvent>(SleepStopSink::Get());
                holder->AddEventSink<RE::TESDeathEvent>(DeathSink::Get());
            }
            Scheduler::Get().Start();
            if (!g_tickStarted.exchange(true)) {
                Scheduler::Get().After(1000ms, []() { Tick(); });
                Scheduler::Get().After(5s, []() { StatusLoop(); });
            }
            logger::info("Ready{}", g_chim ? "" : " (CHIM not found)");
            break;
        case SKSE::MessagingInterface::kPreLoadGame:
            g_gameReady = false;
            break;
        case SKSE::MessagingInterface::kNewGame:
        case SKSE::MessagingInterface::kPostLoadGame:
            OnGameReady();
            break;
        default:
            break;
        }
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* skse)
{
    SKSE::Init(skse);
    SetupLog();
    LoadIniSettings();
    ApplyLogLevel();
    logger::info("CHIM Injury Framework {} for CHIM loading (enabled={}, debug={})", kPluginVersion, g_settings.enabled, g_settings.debug);
    if (auto serialization = SKSE::GetSerializationInterface()) {
        serialization->SetUniqueID(kSerializationId);
        serialization->SetSaveCallback(OnSave);
        serialization->SetRevertCallback(OnRevert);
        serialization->SetLoadCallback(OnLoad);
    }
    if (auto messaging = SKSE::GetMessagingInterface()) {
        messaging->RegisterListener(OnMessage);
    }
    return true;
}
