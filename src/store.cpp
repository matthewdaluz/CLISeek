#include "cliseek.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <ctime>
#include <fcntl.h>
#include <map>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace cli {
using std::runtime_error;

string trim(const string& s) {
    auto i = s.find_first_not_of(" \n\t\r");
    return i == string::npos ? "" : s.substr(i, s.find_last_not_of(" \n\t\r") - i + 1);
}

string redact(string s, const string& key) {
    if (key.empty()) return s;
    for (size_t i = 0; (i = s.find(key, i)) != string::npos; i += 10)
        s.replace(i, key.size(), "[REDACTED]");
    return s;
}

// Keep UTF-8 text, but never send terminal controls or bidi overrides to the TTY.
string safe(const string& s) {
    string out;
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned char c = s[i];
        if ((c < 32 && c != '\n' && c != '\t') || c == 127)
            out += '?';
        else if (c == 0xc2 && i + 1 < s.size() && (unsigned char)s[i + 1] < 0xa0) {
            out += '?';
            ++i;
        } else if (c == 0xe2 && i + 2 < s.size() &&
                   ((s[i + 1] == '\x80' && (unsigned char)s[i + 2] >= 0xaa &&
                     (unsigned char)s[i + 2] <= 0xae) ||
                    (s[i + 1] == '\x81' && (unsigned char)s[i + 2] >= 0xa6 &&
                     (unsigned char)s[i + 2] <= 0xa9))) {
            out += '?';
            i += 2;
        } else
            out += s[i];
    }
    return out;
}

namespace {
struct File {
    int fd;
    ~File() {
        if (fd >= 0) close(fd);
    }
};

void writeFile(const fs::path& path, const string& content) {
    string temp = path.string() + ".XXXXXX";
    File file{mkstemp(temp.data())};
    if (file.fd < 0) throw runtime_error("Cannot create a file in " + path.parent_path().string());
    size_t n = 0;
    while (n < content.size()) {
        auto size = write(file.fd, content.data() + n, content.size() - n);
        if (size < 0 && errno == EINTR) continue;
        if (size <= 0) break;
        n += size;
    }
    if (n != content.size() || fsync(file.fd) || rename(temp.c_str(), path.c_str())) {
        unlink(temp.c_str());
        throw runtime_error("Cannot save " + path.string());
    }
}

string readFile(const fs::path& path) {
    File file{open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
    struct stat st{};
    if (file.fd < 0 || fstat(file.fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        st.st_nlink != 1 || fchmod(file.fd, 0600))
        throw runtime_error("Expected a private, user-owned file at " + path.string());
    string content;
    char buf[8192];
    for (;;) {
        auto n = read(file.fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) throw runtime_error("Cannot read " + path.string());
        if (!n) break;
        content.append(buf, n);
    }
    return content;
}

std::map<string, string> config(const fs::path& path, const string& defaults) {
    if (!fs::exists(fs::symlink_status(path))) writeFile(path, defaults);
    std::istringstream stream(readFile(path));
    std::map<string, string> result;
    string line;
    while (std::getline(stream, line)) {
        line = trim(line);
        if (line.empty() || line.front() == '#') continue;
        size_t i = line.find('=');
        if (i == string::npos) throw runtime_error("Expected name=value in " + path.string());
        result[trim(line.substr(0, i))] = trim(line.substr(i + 1));
    }
    return result;
}

bool validId(const string& id) {
    return id.size() >= 15 && id.size() < 60 && id.find_first_not_of("0123456789_") == string::npos;
}
} // namespace

Store::Store(fs::path path) : base(std::move(path)), history(base / "ChatHistory") {
    if (mkdir(history.c_str(), 0700) && errno != EEXIST)
        throw runtime_error("Cannot create ChatHistory beside CLISeek. Move it to a writable folder.");
    File dir{open(history.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW)};
    struct stat st{};
    if (dir.fd < 0 || fstat(dir.fd, &st) || st.st_uid != geteuid() || fchmod(dir.fd, 0700))
        throw runtime_error("ChatHistory must be a private, user-owned directory.");
    config(base / "apikey.conf", "api_key=\n");
    sudoEnabled = config(base / "rootpassword.conf", "enable_sudo=false\n")["enable_sudo"] == "true";
    if (!fs::exists(fs::symlink_status(base / "settings.conf"))) savePreferences();
    auto values = config(base / "settings.conf", "");
    if (!values["model"].empty()) preferences.model = values["model"];
    if (!values["reasoning"].empty()) preferences.effort = values["reasoning"];
    preferences.color = values["color"] != "false";
    int t{};
    const auto& s = values["timeout_seconds"];
    auto end = s.data() + s.size();
    auto parsed = std::from_chars(s.data(), end, t);
    if (parsed.ptr == end && parsed.ec == std::errc{} && t >= 1 && t <= 86400) preferences.timeout = t;
}

string Store::apiKey() const {
    string key = config(base / "apikey.conf", "api_key=\n")["api_key"];
    if (key.empty() ||
        std::any_of(key.begin(), key.end(), [](unsigned char c) { return c <= 32 || c >= 127; }))
        throw runtime_error("Set api_key in " + (base / "apikey.conf").string() + " and try again.");
    return key;
}

void Store::savePreferences() const {
    const auto& p = preferences;
    writeFile(base / "settings.conf", "model=" + p.model + "\nreasoning=" + p.effort +
                                          "\ncolor=" + (p.color ? "true" : "false") +
                                          "\ntimeout_seconds=" + std::to_string(p.timeout) + "\n");
}

std::vector<string> Store::list() const {
    std::vector<string> ids;
    for (auto& e : fs::directory_iterator(history)) {
        string id = e.path().stem();
        if (e.path().extension() == ".json" && validId(id) && fs::is_regular_file(e.symlink_status()))
            ids.push_back(id);
    }
    std::sort(ids.rbegin(), ids.rend());
    return ids;
}

Json Store::create() const {
    std::time_t now = std::time(nullptr);
    char stamp[32];
    std::strftime(stamp, sizeof stamp, "%Y%m%d_%H%M%S", std::localtime(&now));
    string id = string(stamp) + "_" + std::to_string(getpid()) + "_" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    return {{"id", id},
            {"title", stamp},
            {"model", preferences.model},
            {"effort", preferences.effort},
            {"messages", Json::array()}};
}

string Store::transcript(const string& id) const {
    if (!validId(id)) throw runtime_error("Invalid chat identifier.");
    return safe(readFile(history / (id + ".txt")));
}

Json Store::load(const string& id) const {
    if (!validId(id)) throw runtime_error("Invalid chat identifier.");
    try {
        auto chat = Json::parse(readFile(history / (id + ".json")));
        if (chat.at("id") != id || !chat.at("title").is_string() || !chat.at("model").is_string() ||
            !chat.at("effort").is_string() || !chat.at("messages").is_array())
            throw runtime_error("Invalid chat format.");
        for (const auto& m : chat.at("messages")) {
            auto role = m.at("role").get<string>();
            if ((role != "assistant" && role != "user" && role != "tool") ||
                !m.at("content").is_string())
                throw runtime_error("Invalid message.");
        }
        return chat;
    } catch (const Json::exception&) {
        throw runtime_error("Damaged chat data. The .txt transcript may still be readable.");
    }
}

void Store::save(const Json& chat, const string& key) const {
    string id = chat.at("id");
    if (!validId(id)) throw runtime_error("Invalid chat identifier.");
    std::ostringstream text;
    text << chat.at("title").get<string>() << "\n\n";
    for (const auto& m : chat.at("messages")) {
        auto role = m.at("role").get<string>();
        const auto& content = m.at("content").get_ref<const string&>();
        if (role != "assistant" || !trim(content).empty()) {
            text << (role == "assistant" ? "DeepSeek"
                     : role == "tool"    ? "Command result"
                                         : "You")
                 << "\n"
                 << content << "\n";
        }
        if (m.contains("tool_calls")) {
            for (auto& call : m.at("tool_calls"))
                text << "Requested command  " << call.at("function").at("arguments").get<string>()
                     << "\n";
        }
        text << "\n";
    }
    writeFile(history / (id + ".json"), redact(chat.dump(2), key) + "\n");
    writeFile(history / (id + ".txt"), safe(redact(text.str(), key)));
}

void Store::remove(const string& id) const {
    if (!validId(id)) throw runtime_error("Invalid chat identifier.");
    fs::remove(history / (id + ".txt"));
    fs::remove(history / (id + ".json"));
}
} // namespace cli
