#include "cliseek.hpp"

#include <algorithm>
#include <charconv>
#include <curl/curl.h>
#include <iostream>
#include <sys/stat.h>
#include <unistd.h>

namespace cli {
using std::cout;
using std::runtime_error;

std::optional<string> input(const string& prompt) {
    cout << prompt << std::flush;
    string line;
    if (!std::getline(std::cin, line)) {
        if (interrupted) std::cin.clear();
        return {};
    }
    return line;
}

bool confirm(const string& prompt) {
    auto s = input(prompt + " [y/N] ");
    return !interrupted && s && (*s == "y" || *s == "Y" || *s == "yes");
}

namespace {
int choose(int max) {
    auto line = input("Select > ");
    if (!line || interrupted) return 0;
    auto s = trim(*line);
    int n = -1;
    auto end = s.data() + s.size();
    auto r = std::from_chars(s.data(), end, n);
    if (r.ec == std::errc{} && r.ptr == end && n >= 0 && n <= max) return n;
    cout << "Choose a number from 0 to " << max << ".\n";
    return -1;
}

string modeName(Mode mode) {
    if (mode == Mode::Auto) return "AUTO-APPROVE ALL";
    if (mode == Mode::Manual) return "Manual";
    return "Disabled";
}

const char* help = "  /menu       Return to the main menu     /new        Start a fresh chat\n"
                   "  /model      Choose a model              /reasoning  Set reasoning effort\n"
                   "  /commands   Set command permissions     /exit       Quit CLISeek\n"
                   "  /multi      Enter multiple lines, then type /send on its own line\n"
                   "  /help       Show this list              Ctrl+C      Interrupt work\n";

class App {
    Store store;
    Api api;
    string sudoPath;
    std::vector<Model> models = fallbackModels();
    bool fetched = false;
    bool quit = false;

    string color(const char* ansi) const {
        return store.preferences.color && isatty(STDOUT_FILENO) && !getenv("NO_COLOR") ? ansi : "";
    }
    string accent() const { return color("\033[1;36m"); }
    string reset() const { return color("\033[0m"); }

    void discover(bool refresh = false) {
        if (fetched && !refresh) return;
        try {
            models = api.models(store.apiKey());
            fetched = true;
            const auto& p = store.preferences;
            auto selected =
                std::find_if(models.begin(), models.end(), [&](auto& m) { return m.id == p.model; });
            if (selected == models.end()) {
                cout << "Previous model unavailable. Using " << models.front().id << ".\n";
                selectModel(models.front());
            } else
                selectModel(*selected);
        } catch (const Json::exception&) {
            cout << "Model list unreadable. Using the local list.\n";
        } catch (const runtime_error& e) {
            cout << safe(e.what()) << " Using the local model list.\n";
        }
    }

    void selectModel(const Model& m) {
        auto& p = store.preferences;
        p.model = m.id;
        if (p.effort != "off" && std::find(m.levels.begin(), m.levels.end(), p.effort) == m.levels.end())
            p.effort = m.defaultLevel;
    }

    void selection(bool effort, Json* chat = nullptr) {
        auto& p = store.preferences;
        auto saved = p;
        if (chat) {
            p.model = chat->at("model");
            p.effort = chat->at("effort");
        }
        discover(!effort);
        if (effort) {
            std::vector<string> levels{"off"};
            for (const auto& m : models)
                if (m.id == p.model) levels.insert(levels.end(), m.levels.begin(), m.levels.end());
            cout << "\nReasoning effort\n";
            for (size_t i = 0; i < levels.size(); ++i)
                cout << "  [" << i + 1 << "] " << levels[i] << (p.effort == levels[i] ? " *" : "")
                     << '\n';
            cout << "  [0] Back\n";
            auto n = choose(levels.size());
            if (n <= 0) {
                p = saved;
                return;
            }
            p.effort = levels[n - 1];
        } else {
            cout << "\nAvailable models\n";
            size_t i = 0;
            for (const auto& m : models)
                cout << "  [" << ++i << "] " << safe(m.name) << " (" << m.id << ")"
                     << (m.id == p.model ? " *" : "") << '\n';
            cout << "  [0] Back\n";
            auto n = choose(models.size());
            if (n <= 0) {
                p = saved;
                return;
            }
            selectModel(models[n - 1]);
        }
        store.savePreferences();
        if (chat) {
            (*chat)["model"] = p.model;
            (*chat)["effort"] = p.effort;
            if (!chat->at("messages").empty()) store.save(*chat, store.apiKey());
        }
    }

    Mode permissions(Mode current) {
        cout << "\nCommand permissions for this chat only\n"
             << "  [1] Disabled\n  [2] Manual approval and result review\n"
             << "  [3] Auto-approve all commands and share results\n  [0] Back\n"
             << "Commands can read and change your files and use the network.\n"
             << (store.sudoEnabled ? "Sudo enabled. Approved commands may change the whole system.\n"
                                   : "Sudo disabled. Set enable_sudo=true in rootpassword.conf and "
                                     "restart to enable it.\n");
        auto n = choose(3);
        if (n <= 0) return current;
        if (n == 1) return Mode::Off;
        if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO))
            throw runtime_error("Enabling commands requires an interactive terminal.");
        if (n == 2) return Mode::Manual;
        cout << color("\033[1;31m") << "WARNING  DeepSeek can run arbitrary Bash commands without review"
             << (store.sudoEnabled ? ", including sudo commands" : "") << ".\n"
             << "This can delete files, expose secrets and send command output to DeepSeek.\n"
             << reset();
        auto line = input("Type AUTO to enable for this session > ");
        return !interrupted && line && *line == "AUTO" ? Mode::Auto : current;
    }

    void turn(Json& chat, Mode mode, string prompt) {
        const auto key = store.apiKey();
        auto& messages = chat.at("messages");
        const auto previous = messages.size();
        messages.push_back({{"role", "user"}, {"content", redact(prompt, key)}});
        int count = 0;
        Runner runner{sudoPath, store.sudoEnabled, store.preferences.timeout};
        try {
            while (!interrupted) {
                bool started = false;
                string buffer;
                auto display = [&](const string& part) {
                    buffer += part;
                    if (!started) {
                        if (trim(buffer).empty()) return;
                        cout << accent() << "\nDeepSeek" << reset() << "  ";
                        started = true;
                    }
                    buffer = redact(buffer, key);
                    // Hold a partial match when the API key crosses event boundaries.
                    size_t hold = key.empty() ? 0 : std::min(key.size() - 1, buffer.size());
                    while (hold && buffer.compare(buffer.size() - hold, hold,
                                                 std::string_view(key).substr(0, hold)) != 0)
                        --hold;
                    cout << safe(buffer.substr(0, buffer.size() - hold)) << std::flush;
                    buffer.erase(0, buffer.size() - hold);
                };
                auto response =
                    api.complete(key, chat, mode != Mode::Off && count < 20, store.sudoEnabled, display);
                if (started) cout << safe(buffer) << "\n";
                if (interrupted) throw runtime_error("Cancelled.");
                if (!response.contains("tool_calls")) {
                    messages.push_back(std::move(response));
                    store.save(chat, key);
                    return;
                }
                const auto& calls = response.at("tool_calls");
                if (calls.size() > size_t(20 - count))
                    throw runtime_error("Command limit reached. Batch skipped.");
                messages.push_back(response);
                for (auto& call : calls) {
                    string result;
                    try {
                        result = runner.run(call, mode, key);
                    } catch (const std::exception&) {
                        result = "Command processing failed.";
                    }
                    messages.push_back(
                        {{"role", "tool"}, {"tool_call_id", call.at("id")}, {"content", result}});
                    ++count;
                }
                store.save(chat, key);
                if (count == 20) cout << "Command limit reached. Requesting the final answer.\n";
            }
            throw runtime_error("Cancelled.");
        } catch (...) {
            if (messages.size() == previous + 1) messages.erase(previous);
            throw;
        }
    }

    void conversation(Json chat, Mode mode = Mode::Off) {
        cout << "\nType /help for commands or /menu to go back.\n";
        while (!quit && !std::cin.eof()) {
            interrupted = 0;
            cout << "\n[" << safe(chat.at("model").get<string>()) << " | "
                 << safe(chat.at("effort").get<string>()) << " | Commands "
                 << (mode == Mode::Auto ? color("\033[1;31m") : "") << modeName(mode) << reset()
                 << (store.sudoEnabled ? " | sudo enabled" : " | sudo off") << "]\n";
            auto line = input(accent() + "You" + reset() + " > ");
            if (interrupted) continue;
            if (!line || *line == "/menu") return;
            try {
                if (*line == "/exit") {
                    quit = true;
                    return;
                }
                if (*line == "/help") {
                    cout << help;
                    continue;
                }
                if (*line == "/commands") {
                    mode = permissions(mode);
                    continue;
                }
                if (*line == "/model" || *line == "/reasoning") {
                    selection(*line == "/reasoning", &chat);
                    continue;
                }
                if (*line == "/new") {
                    chat = store.create();
                    mode = Mode::Off;
                    continue;
                }
                if (*line == "/multi") {
                    cout << "Finish with /send or discard with /cancel.\n";
                    line->clear();
                    while (true) {
                        auto part = input("... ");
                        if (!part || *part == "/cancel" || interrupted) {
                            line->clear();
                            break;
                        }
                        if (*part == "/send") break;
                        *line += *part + "\n";
                    }
                }
                if (!trim(*line).empty()) turn(chat, mode, *line);
            } catch (const Json::exception&) {
                cout << "\nInvalid message format. Check the saved chat or API response.\n";
            } catch (const std::exception& e) {
                cout << "\n" << safe(e.what()) << "\n";
            }
        }
    }

    void history() {
        auto ids = store.list();
        if (ids.empty()) {
            cout << "No saved chats yet.\n";
            return;
        }
        cout << "\nSaved chats\n";
        int i = 0;
        for (auto& id : ids) {
            string title;
            try {
                title = store.load(id).at("title").get<string>();
            } catch (const std::exception&) {
                title = id + " (damaged)";
            }
            cout << "  [" << ++i << "] " << safe(title) << "\n";
        }
        cout << "  [0] Back\n";
        int n = choose(ids.size());
        if (n <= 0) return;
        auto id = ids[n - 1];
        cout << "[1] View  [2] Resume  [3] Rename  [4] Delete  [0] Back\n";
        auto action = choose(4);
        if (action <= 0) return;
        if (action == 4) {
            if (confirm("Delete both files permanently?")) store.remove(id);
            return;
        }
        if (action == 1 || action == 2) {
            try {
                cout << store.transcript(id) << "\n";
            } catch (const runtime_error&) {
                if (action == 1) throw;
                cout << "Transcript unavailable. Resuming from the saved JSON.\n";
            }
        }
        if (action == 1) return;
        auto chat = store.load(id);
        if (action == 2) {
            store.apiKey();
            conversation(std::move(chat));
        } else if (auto title = input("New title > "); title && !trim(*title).empty()) {
            chat["title"] = safe(trim(*title));
            store.save(chat, "");
        }
    }

    void settings() {
        auto& p = store.preferences;
        cout << "\nData folder  " << safe(store.base.string()) << "\n"
             << "[1] Toggle color (" << (p.color ? "on" : "off") << ")\n"
             << "[2] Command timeout (" << p.timeout << " seconds)\n[0] Back\n";
        int n = choose(2);
        if (n == 1)
            p.color = !p.color;
        else if (n == 2) {
            cout << "Enter seconds from 1 to 86400 or 0 to cancel.\n";
            int val = choose(86400);
            if (val > 0) p.timeout = val;
        }
        store.savePreferences();
    }

  public:
    App(string endpoint, string sudo)
        : store(fs::read_symlink("/proc/self/exe").parent_path()), api(std::move(endpoint)),
          sudoPath(std::move(sudo)) {}

    void run() {
        try {
            store.apiKey();
        } catch (const runtime_error& e) {
            cout << safe(e.what()) << "\n";
        }
        while (!quit && !std::cin.eof()) {
            interrupted = 0;
            auto& p = store.preferences;
            cout << "\n"
                 << accent() << "  CLISeek" << reset() << "   DeepSeek for Linux\n\n"
                 << "  Model       " << safe(p.model) << "\n  Reasoning   " << safe(p.effort)
                 << "\n  Commands    Disabled\n  Sudo        "
                 << (store.sudoEnabled ? "Enabled" : "Disabled")
                 << "\n\n  [1] New chat            [2] Chat history\n"
                 << "  [3] Select model        [4] Reasoning level\n"
                 << "  [5] Command permissions [6] Settings\n  [0] Exit\n";
            try {
                switch (choose(6)) {
                case 0:
                    return;
                case 1:
                    store.apiKey();
                    discover();
                    if (!interrupted) conversation(store.create());
                    break;
                case 2:
                    history();
                    break;
                case 3:
                    selection(false);
                    break;
                case 4:
                    selection(true);
                    break;
                case 5: {
                    cout << "Start a new chat with command access. In an existing chat use /commands.\n";
                    Mode mode = permissions(Mode::Off);
                    if (mode != Mode::Off) {
                        store.apiKey();
                        discover();
                        if (!interrupted) conversation(store.create(), mode);
                    }
                    break;
                }
                case 6:
                    settings();
                    break;
                }
            } catch (const Json::exception&) {
                cout << "Invalid chat or model data.\n";
            } catch (const std::exception& e) {
                cout << safe(e.what()) << "\n";
            }
        }
    }
};
} // namespace

int start(const string& endpoint, const string& sudoPath) {
    if (geteuid() == 0 || geteuid() != getuid()) {
        std::cerr
            << "Run CLISeek as an ordinary user. Use rootpassword.conf to enable sudo for commands.\n";
        return 1;
    }
    umask(0077);
    struct sigaction sa{};
    sa.sa_handler = [](int) { interrupted = 1; };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return 1;
    int status = 0;
    try {
        App(endpoint, sudoPath).run();
    } catch (const std::exception& e) {
        std::cerr << safe(e.what()) << "\n";
        status = 1;
    }
    curl_global_cleanup();
    return status;
}
} // namespace cli
