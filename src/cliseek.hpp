#pragma once

#include <csignal>
#include <filesystem>
#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace cli {
using Json = nlohmann::json;
namespace fs = std::filesystem;
using std::string;
inline volatile sig_atomic_t interrupted = 0;

string safe(const string& text);
string redact(string text, const string& key);
string trim(const string& s);
struct Settings {
    string model = "deepseek-flash";
    string effort = "high";
    bool color = true;
    int timeout = 120;
};

struct Store {
    fs::path base, history;
    Settings preferences;
    bool sudoEnabled = false;
    explicit Store(fs::path path);
    string apiKey() const;
    void savePreferences() const;
    std::vector<string> list() const;
    string transcript(const string& id) const;
    Json load(const string& id) const;
    void save(const Json& chat, const string& key) const;
    void remove(const string& id) const;
    Json create() const;
};

struct Model {
    string id, name;
    std::vector<string> levels;
    string defaultLevel;
};
std::vector<Model> fallbackModels();
class Api {
    string endpoint;
    void request(const string& resource, const string& key, const string& body,
                 const std::function<void(const string&)>& consume);

  public:
    explicit Api(string url) : endpoint(std::move(url)) {}
    std::vector<Model> models(const string& key);
    Json complete(const string& key, const Json& chat, bool tools, bool sudoEnabled,
                  const std::function<void(const string&)>& display);
};

enum class Mode { Off, Manual, Auto };
struct Runner {
    string sudoPath;
    bool allowRoot;
    int timeout;
    string run(const Json& call, Mode mode, const string& key) const;
};
std::optional<string> input(const string& prompt);
bool confirm(const string& prompt);
int start(const string& endpoint, const string& sudoPath);
} // namespace cli
