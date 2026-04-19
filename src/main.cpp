#include <crow.h>
#include <nlohmann/json.hpp>

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <regex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

using json = nlohmann::json;
namespace fs = std::filesystem;

struct Question {
    std::string question;
    std::vector<std::string> options;
    int correctAnswer = -1;
    std::string difficulty = "medium";
    std::string language;
    std::string domain;
    std::string explanation;
};

struct QuizSession {
    std::string quizId;
    std::vector<Question> questions;
    std::vector<int> answers;
    int score = 0;
    std::string skillLevel = "beginner";
    std::vector<std::string> topics;
    std::vector<std::string> languages;
    std::vector<std::string> domains;
    std::string createdAt;
};

struct HttpResponse {
    int status = 0;
    std::string body;
    std::string error;
};

std::string trim(std::string value) {
    auto notSpace = [](unsigned char c) { return !std::isspace(c); };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), notSpace));
    value.erase(std::find_if(value.rbegin(), value.rend(), notSpace).base(), value.end());
    return value;
}

void loadDotEnvFile(const fs::path& filePath) {
    if (!fs::exists(filePath)) {
        return;
    }

    std::ifstream in(filePath);
    if (!in.is_open()) {
        return;
    }

    std::string line;
    while (std::getline(in, line)) {
        const std::string trimmed = trim(line);
        if (trimmed.empty() || trimmed[0] == '#') {
            continue;
        }

        const auto equals = trimmed.find('=');
        if (equals == std::string::npos || equals == 0) {
            continue;
        }

        std::string key = trim(trimmed.substr(0, equals));
        std::string value = trim(trimmed.substr(equals + 1));
        if (key.empty()) {
            continue;
        }

        if (std::getenv(key.c_str()) != nullptr) {
            continue;
        }

        if (value.size() >= 2 &&
            ((value.front() == '"' && value.back() == '"') ||
             (value.front() == '\'' && value.back() == '\''))) {
            value = value.substr(1, value.size() - 2);
        }

#ifdef _WIN32
        _putenv_s(key.c_str(), value.c_str());
#else
        setenv(key.c_str(), value.c_str(), 0);
#endif
    }
}

void loadDotEnv() {
    loadDotEnvFile(fs::current_path() / ".env");
    loadDotEnvFile(fs::current_path().parent_path() / ".env");
}

std::string toLower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

std::string normalizeKey(const std::string& value) {
    std::string lower = toLower(value);
    std::string out;
    out.reserve(lower.size());
    for (char c : lower) {
        if (std::isalnum(static_cast<unsigned char>(c))) {
            out.push_back(c);
        }
    }
    return out;
}

std::string nowIsoUtc() {
    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm utcTm{};
    gmtime_s(&utcTm, &t);
    std::ostringstream out;
    out << std::put_time(&utcTm, "%Y-%m-%dT%H:%M:%SZ");
    return out.str();
}

std::vector<std::string> splitCsv(const std::string& input) {
    std::vector<std::string> values;
    std::stringstream ss(input);
    std::string token;
    while (std::getline(ss, token, ',')) {
        token = trim(token);
        if (!token.empty()) {
            values.push_back(token);
        }
    }
    return values;
}

std::string urlEncode(const std::string& value) {
    std::ostringstream escaped;
    escaped.fill('0');
    escaped << std::hex << std::uppercase;

    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            escaped << c;
        } else {
            escaped << '%' << std::setw(2) << static_cast<int>(c);
        }
    }
    return escaped.str();
}

std::wstring toWide(const std::string& input) {
    if (input.empty()) {
        return L"";
    }
    const int len = MultiByteToWideChar(CP_UTF8, 0, input.c_str(), -1, nullptr, 0);
    if (len <= 0) {
        return L"";
    }
    std::wstring wide(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, input.c_str(), -1, wide.data(), len);
    if (!wide.empty() && wide.back() == L'\0') {
        wide.pop_back();
    }
    return wide;
}

std::string generateQuizId() {
    static std::mt19937_64 rng{std::random_device{}()};
    std::uniform_int_distribution<int> hexDist(0, 15);

    const auto epoch = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();

    std::ostringstream out;
    out << std::hex << epoch << '-';
    for (int i = 0; i < 10; ++i) {
        out << std::hex << hexDist(rng);
    }
    return out.str();
}

class WinHttpClient {
  public:
    static HttpResponse request(
        const std::string& method,
        const std::string& url,
        const std::map<std::string, std::string>& headers = {},
        const std::string& body = "") {
        static const std::regex urlRegex(R"(^(https?)://([^/:]+)(?::(\d+))?(\/.*)?$)",
                                         std::regex::icase);

        std::smatch match;
        if (!std::regex_match(url, match, urlRegex)) {
            return {.status = 0, .body = "", .error = "Invalid URL: " + url};
        }

        const std::string scheme = toLower(match[1].str());
        const std::string host = match[2].str();
        const std::string portStr = match[3].matched ? match[3].str() : "";
        const std::string path = match[4].matched ? match[4].str() : "/";

        const bool isSecure = scheme == "https";
        const INTERNET_PORT port =
            portStr.empty() ? (isSecure ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT)
                            : static_cast<INTERNET_PORT>(std::stoi(portStr));

        HINTERNET session = WinHttpOpen(L"IssueQuestCpp/1.0",
                                        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                        WINHTTP_NO_PROXY_NAME,
                                        WINHTTP_NO_PROXY_BYPASS,
                                        0);
        if (!session) {
            return {.status = 0, .body = "", .error = "WinHttpOpen failed"};
        }

        HttpResponse response;
        HINTERNET connection = nullptr;
        HINTERNET requestHandle = nullptr;

        do {
            connection = WinHttpConnect(session, toWide(host).c_str(), port, 0);
            if (!connection) {
                response.error = "WinHttpConnect failed";
                break;
            }

            DWORD flags = isSecure ? WINHTTP_FLAG_SECURE : 0;
            requestHandle = WinHttpOpenRequest(connection,
                                               toWide(method).c_str(),
                                               toWide(path).c_str(),
                                               nullptr,
                                               WINHTTP_NO_REFERER,
                                               WINHTTP_DEFAULT_ACCEPT_TYPES,
                                               flags);
            if (!requestHandle) {
                response.error = "WinHttpOpenRequest failed";
                break;
            }

            std::wstring allHeaders;
            for (const auto& [key, value] : headers) {
                allHeaders += toWide(key + ": " + value + "\r\n");
            }

            const LPVOID requestBody = body.empty() ? WINHTTP_NO_REQUEST_DATA
                                                    : const_cast<char*>(body.data());
            const DWORD requestBodyLen = static_cast<DWORD>(body.size());

            if (!WinHttpSendRequest(requestHandle,
                                    allHeaders.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS
                                                       : allHeaders.c_str(),
                                    allHeaders.empty() ? 0 : static_cast<DWORD>(allHeaders.size()),
                                    requestBody,
                                    requestBodyLen,
                                    requestBodyLen,
                                    0)) {
                response.error = "WinHttpSendRequest failed";
                break;
            }

            if (!WinHttpReceiveResponse(requestHandle, nullptr)) {
                response.error = "WinHttpReceiveResponse failed";
                break;
            }

            DWORD statusCode = 0;
            DWORD statusCodeSize = sizeof(statusCode);
            WinHttpQueryHeaders(requestHandle,
                                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX,
                                &statusCode,
                                &statusCodeSize,
                                WINHTTP_NO_HEADER_INDEX);
            response.status = static_cast<int>(statusCode);

            std::string bodyBuffer;
            while (true) {
                DWORD bytesAvailable = 0;
                if (!WinHttpQueryDataAvailable(requestHandle, &bytesAvailable)) {
                    response.error = "WinHttpQueryDataAvailable failed";
                    break;
                }
                if (bytesAvailable == 0) {
                    break;
                }

                std::string chunk(bytesAvailable, '\0');
                DWORD bytesRead = 0;
                if (!WinHttpReadData(requestHandle, chunk.data(), bytesAvailable, &bytesRead)) {
                    response.error = "WinHttpReadData failed";
                    break;
                }
                chunk.resize(bytesRead);
                bodyBuffer += chunk;
            }

            response.body = std::move(bodyBuffer);
        } while (false);

        if (requestHandle) {
            WinHttpCloseHandle(requestHandle);
        }
        if (connection) {
            WinHttpCloseHandle(connection);
        }
        WinHttpCloseHandle(session);
        return response;
    }
};

class QuestionBank {
  public:
    bool load(const std::vector<fs::path>& candidates) {
        for (const auto& path : candidates) {
            if (!fs::exists(path)) {
                continue;
            }
            std::ifstream file(path);
            if (!file.is_open()) {
                continue;
            }

            json root;
            try {
                file >> root;
            } catch (...) {
                continue;
            }

            loadFromJson(root);
            loadedFrom_ = path.string();
            return !bank_.empty();
        }
        return false;
    }

    std::string loadedFrom() const { return loadedFrom_; }

    std::vector<Question> generate(const std::string& domainInput,
                                   const std::vector<std::string>& languagesInput,
                                   size_t count) {
        std::vector<std::string> languages = languagesInput;
        if (languages.empty()) {
            languages.push_back("javascript");
        }

        const size_t perLanguage = std::max<size_t>(1, (count + languages.size() - 1) / languages.size());
        std::vector<Question> collected;

        for (const auto& language : languages) {
            auto batch = fetchForLanguage(domainInput, language, perLanguage);
            collected.insert(collected.end(), batch.begin(), batch.end());
        }

        std::shuffle(collected.begin(), collected.end(), rng_);
        if (collected.size() > count) {
            collected.resize(count);
        }
        return collected;
    }

  private:
    void loadFromJson(const json& root) {
        bank_.clear();
        for (const auto& [domain, languageNode] : root.items()) {
            const auto domainKey = normalizeKey(domain);
            if (!languageNode.is_object()) {
                continue;
            }
            for (const auto& [language, setsNode] : languageNode.items()) {
                const auto langKey = normalizeKey(language);
                if (!setsNode.is_array()) {
                    continue;
                }

                std::vector<std::vector<Question>> sets;
                for (const auto& setNode : setsNode) {
                    if (!setNode.is_array()) {
                        continue;
                    }
                    std::vector<Question> questions;
                    for (const auto& qNode : setNode) {
                        Question q;
                        q.question = qNode.value("question", "");
                        q.correctAnswer = qNode.value("correctAnswer", -1);
                        q.difficulty = toLower(qNode.value("difficulty", "medium"));
                        q.language = language;
                        q.domain = domain;
                        q.explanation = qNode.value("explanation", "");

                        if (qNode.contains("options") && qNode["options"].is_array()) {
                            for (const auto& option : qNode["options"]) {
                                q.options.push_back(option.get<std::string>());
                            }
                        }
                        if (!q.question.empty() && !q.options.empty()) {
                            questions.push_back(std::move(q));
                        }
                    }

                    if (!questions.empty()) {
                        sets.push_back(std::move(questions));
                    }
                }

                if (!sets.empty()) {
                    bank_[domainKey][langKey] = std::move(sets);
                }
            }
        }
    }

    std::vector<Question> fetchForLanguage(const std::string& domainInput,
                                           const std::string& languageInput,
                                           size_t count) {
        const auto domainKey = normalizeKey(domainInput);
        const auto languageKey = normalizeKey(languageInput);
        auto domainIt = bank_.find(domainKey);
        if (domainIt == bank_.end()) {
            return createGenericQuestions(domainInput, languageInput, count);
        }

        auto languageIt = domainIt->second.find(languageKey);
        if (languageIt == domainIt->second.end()) {
            return createGenericQuestions(domainInput, languageInput, count);
        }

        auto& sets = languageIt->second;
        if (sets.empty()) {
            return createGenericQuestions(domainInput, languageInput, count);
        }

        const std::string rotationKey = domainKey + ":" + languageKey;
        size_t startIndex = lastSetUsed_[rotationKey] % sets.size();
        lastSetUsed_[rotationKey] = static_cast<int>((startIndex + 1) % sets.size());

        std::vector<Question> selected;
        for (size_t setOffset = 0; setOffset < sets.size() && selected.size() < count; ++setOffset) {
            const size_t setIndex = (startIndex + setOffset) % sets.size();
            for (const auto& q : sets[setIndex]) {
                selected.push_back(q);
                if (selected.size() >= count) {
                    break;
                }
            }
        }

        if (selected.empty()) {
            return createGenericQuestions(domainInput, languageInput, count);
        }
        return selected;
    }

    std::vector<Question> createGenericQuestions(const std::string& domain,
                                                 const std::string& language,
                                                 size_t count) {
        std::vector<Question> templates{
            {
                "What is a key principle when developing " + domain + " applications with " + language + "?",
                {"A. Write code without planning",
                 "B. Follow best practices and design patterns",
                 "C. Avoid testing",
                 "D. Use only global variables"},
                1,
                "easy",
                language,
                domain,
                "Following best practices ensures maintainable and scalable code.",
            },
            {
                "Which debugging approach is most effective in " + language + " for " + domain + "?",
                {"A. Print statements only",
                 "B. Using a debugger with breakpoints",
                 "C. Ignoring errors",
                 "D. Commenting out code randomly"},
                1,
                "medium",
                language,
                domain,
                "Debuggers with breakpoints allow systematic examination of code execution.",
            },
            {
                "What is essential for " + domain + " project organization in " + language + "?",
                {"A. Single file for everything",
                 "B. Proper folder structure and modules",
                 "C. No documentation",
                 "D. Hard-coded values everywhere"},
                1,
                "medium",
                language,
                domain,
                "Good organization improves maintainability and collaboration.",
            },
            {
                "What testing strategy should " + domain + " developers using " + language + " prioritize?",
                {"A. No testing needed",
                 "B. Manual testing only",
                 "C. Automated unit and integration tests",
                 "D. Testing in production"},
                2,
                "hard",
                language,
                domain,
                "Automated tests catch regressions early.",
            },
            {
                "What security consideration is critical for " + domain + " applications in " + language + "?",
                {"A. Security is not important",
                 "B. Input validation and sanitization",
                 "C. Storing passwords in plain text",
                 "D. Public API keys in code"},
                1,
                "hard",
                language,
                domain,
                "Input validation prevents common injection attacks.",
            },
        };

        if (count < templates.size()) {
            templates.resize(count);
        } else {
            while (templates.size() < count) {
                templates.push_back(templates[templates.size() % 5]);
            }
        }
        return templates;
    }

    std::unordered_map<std::string,
                       std::unordered_map<std::string, std::vector<std::vector<Question>>>>
        bank_;
    std::unordered_map<std::string, int> lastSetUsed_;
    std::string loadedFrom_;
    std::mt19937 rng_{std::random_device{}()};
};

class MongoDataApiClient {
  public:
    MongoDataApiClient() {
        const char* baseUrl = std::getenv("MONGO_DATA_API_URL");
        const char* apiKey = std::getenv("MONGO_DATA_API_KEY");
        const char* dataSource = std::getenv("MONGO_DATA_SOURCE");
        const char* db = std::getenv("MONGO_DB");
        const char* collection = std::getenv("MONGO_COLLECTION");

        if (baseUrl && apiKey) {
            baseUrl_ = baseUrl;
            apiKey_ = apiKey;
            dataSource_ = dataSource ? dataSource : "Cluster0";
            database_ = db ? db : "quizapp";
            collection_ = collection ? collection : "quizzes";
            enabled_ = true;
        }
    }

    bool enabled() const { return enabled_; }

    void insertQuiz(const QuizSession& session) const {
        if (!enabled_) {
            return;
        }

        json questions = json::array();
        for (const auto& q : session.questions) {
            questions.push_back({
                {"question", q.question},
                {"options", q.options},
                {"correctAnswer", q.correctAnswer},
                {"difficulty", q.difficulty},
                {"language", q.language},
                {"domain", q.domain},
            });
        }

        json payload{
            {"dataSource", dataSource_},
            {"database", database_},
            {"collection", collection_},
            {"document",
             {
                 {"quizId", session.quizId},
                 {"topics", session.topics},
                 {"languages", session.languages},
                 {"domains", session.domains},
                 {"questions", questions},
                 {"createdAt", session.createdAt},
             }},
        };

        post("/action/insertOne", payload);
    }

    void updateResult(const QuizSession& session) const {
        if (!enabled_) {
            return;
        }

        json payload{
            {"dataSource", dataSource_},
            {"database", database_},
            {"collection", collection_},
            {"filter", {{"quizId", session.quizId}}},
            {"update",
             {{"$set",
               {{"answers", session.answers},
                {"score", session.score},
                {"skillLevel", session.skillLevel}}}}},
        };

        post("/action/updateOne", payload);
    }

  private:
    void post(const std::string& path, const json& payload) const {
        std::map<std::string, std::string> headers{
            {"Content-Type", "application/json"},
            {"Accept", "application/json"},
            {"api-key", apiKey_},
        };
        WinHttpClient::request("POST", baseUrl_ + path, headers, payload.dump());
    }

    bool enabled_ = false;
    std::string baseUrl_;
    std::string apiKey_;
    std::string dataSource_;
    std::string database_;
    std::string collection_;
};

class GithubService {
  public:
    std::vector<json> getGoodFirstIssues(const std::vector<std::string>& languages,
                                         const std::string& skillLevel) const {
        std::vector<json> issues;

        const std::string labelFilter = getLabelFilter(skillLevel);
        const std::string token = std::getenv("GITHUB_TOKEN") ? std::getenv("GITHUB_TOKEN") : "";

        for (size_t i = 0; i < languages.size() && i < 3; ++i) {
            const auto language = languages[i];
            const auto query = labelFilter + " language:" + language + " state:open";
            const auto url = "https://api.github.com/search/issues?q=" + urlEncode(query) +
                             "&sort=updated&per_page=10";

            std::map<std::string, std::string> headers{
                {"Accept", "application/vnd.github.v3+json"},
                {"User-Agent", "IssueQuest-Cpp/1.0"},
            };

            if (!token.empty()) {
                headers["Authorization"] = "token " + token;
            }

            const HttpResponse response = WinHttpClient::request("GET", url, headers);
            if (response.status < 200 || response.status >= 300) {
                continue;
            }

            json body = json::parse(response.body, nullptr, false);
            if (body.is_discarded() || !body.contains("items") || !body["items"].is_array()) {
                continue;
            }

            for (const auto& item : body["items"]) {
                std::vector<std::string> labels;
                if (item.contains("labels") && item["labels"].is_array()) {
                    for (const auto& label : item["labels"]) {
                        labels.push_back(label.value("name", ""));
                    }
                }

                std::string repo = item.value("repository_url", "");
                const std::string prefix = "https://api.github.com/repos/";
                if (repo.rfind(prefix, 0) == 0) {
                    repo = repo.substr(prefix.size());
                }

                issues.push_back({
                    {"title", item.value("title", "")},
                    {"url", item.value("html_url", "")},
                    {"repo", repo},
                    {"comments", item.value("comments", 0)},
                    {"stars", 0},
                    {"language", language},
                    {"labels", labels},
                    {"createdAt", item.value("created_at", "")},
                    {"updatedAt", item.value("updated_at", "")},
                    {"source", "github-live"},
                });
            }
        }

        if (issues.empty()) {
            return {
                {{"title", "Sample Issue 1"},
                 {"url", "https://github.com/example/repo1/issues/1"},
                 {"repo", "example/repo1"},
                 {"comments", 2},
                 {"stars", 95},
                 {"language", "javascript"},
                 {"labels", {"good first issue"}},
                 {"createdAt", nowIsoUtc()},
                 {"updatedAt", nowIsoUtc()},
                 {"source", "fallback"}},
                {{"title", "Sample Issue 2"},
                 {"url", "https://github.com/example/repo2/issues/2"},
                 {"repo", "example/repo2"},
                 {"comments", 1},
                 {"stars", 87},
                 {"language", "python"},
                 {"labels", {"help wanted"}},
                 {"createdAt", nowIsoUtc()},
                 {"updatedAt", nowIsoUtc()},
                 {"source", "fallback"}},
            };
        }

        std::sort(issues.begin(), issues.end(), [](const json& a, const json& b) {
            return a.value("updatedAt", "") > b.value("updatedAt", "");
        });

        if (issues.size() > 10) {
            issues.resize(10);
        }
        return issues;
    }

  private:
    static std::string getLabelFilter(const std::string& skillLevelRaw) {
        const std::string skillLevel = toLower(trim(skillLevelRaw));
        if (skillLevel == "advanced") {
            return "(label:\"bug\" OR label:\"enhancement\")";
        }
        if (skillLevel == "intermediate") {
            return "label:\"help wanted\"";
        }
        return "label:\"good first issue\"";
    }
};

crow::response jsonResponse(int statusCode, const json& payload) {
    crow::response res(statusCode);
    res.set_header("Content-Type", "application/json");
    res.set_header("Access-Control-Allow-Origin", "*");
    res.body = payload.dump();
    return res;
}

std::optional<json> parseJsonBody(const crow::request& req) {
    json body = json::parse(req.body, nullptr, false);
    if (body.is_discarded()) {
        return std::nullopt;
    }
    return body;
}

std::string detectStaticRoot() {
    std::vector<fs::path> candidates;
    if (const char* envRoot = std::getenv("STATIC_ROOT"); envRoot && *envRoot) {
        candidates.emplace_back(envRoot);
    }

    const fs::path cwd = fs::current_path();
    candidates.push_back(cwd);
    candidates.push_back(cwd / "IssueQuest");
    candidates.push_back(cwd.parent_path());
    candidates.push_back(cwd.parent_path() / "IssueQuest");

    for (const auto& c : candidates) {
        if (fs::exists(c / "index.html")) {
            return c.string();
        }
    }
    return cwd.string();
}

std::string fileToString(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        return "";
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

std::string getSkillLevel(int score, int totalQuestions) {
    if (totalQuestions <= 0) {
        return "beginner";
    }
    const double percentage = (static_cast<double>(score) / static_cast<double>(totalQuestions)) * 100.0;
    if (percentage >= 70.0) {
        return "advanced";
    }
    if (percentage >= 40.0) {
        return "intermediate";
    }
    return "beginner";
}

json getRecommendations(const std::string& skillLevel) {
    if (skillLevel == "advanced") {
        return {
            {"focus", "Lead and mentor"},
            {"suggestions",
             {"Mentor junior developers",
              "Lead open source projects",
              "Write technical articles",
              "Speak at conferences"}},
        };
    }
    if (skillLevel == "intermediate") {
        return {
            {"focus", "Contribute to open source"},
            {"suggestions",
             {"Start with good first issues",
              "Read project documentation",
              "Practice code reviews",
              "Build small projects"}},
        };
    }
    return {
        {"focus", "Build foundational skills"},
        {"suggestions",
         {"Complete basic tutorials",
          "Practice coding exercises",
          "Read documentation",
          "Join beginner communities"}},
    };
}

json questionWithoutAnswer(const Question& q) {
    return {
        {"question", q.question},
        {"options", q.options},
        {"difficulty", q.difficulty},
        {"language", q.language},
        {"domain", q.domain},
    };
}

int main() {
    loadDotEnv();
    crow::SimpleApp app;

    const int port = []() {
        const char* envPort = std::getenv("PORT");
        if (!envPort) {
            return 5000;
        }
        try {
            return std::stoi(envPort);
        } catch (...) {
            return 5000;
        }
    }();

    const std::string staticRoot = detectStaticRoot();
    std::cout << "[IssueQuest] Static root: " << staticRoot << '\n';

    QuestionBank questionBank;
    questionBank.load({
        fs::path(staticRoot) / "cpp-backend" / "data" / "question_bank.json",
        fs::path(staticRoot) / "IssueQuest" / "backend" / "src" / "scripts" / "question_bank.json",
        fs::path(staticRoot) / "IssueQuest" / "backend" / "src" / "scripts" / "seedQuestions.json",
        fs::current_path() / "data" / "question_bank.json",
        fs::current_path().parent_path() / "data" / "question_bank.json",
    });
    if (!questionBank.loadedFrom().empty()) {
        std::cout << "[IssueQuest] Loaded question bank from: " << questionBank.loadedFrom() << '\n';
    } else {
        std::cout << "[IssueQuest] Question bank JSON not found, using generic fallback questions.\n";
    }

    GithubService githubService;
    MongoDataApiClient mongoClient;
    std::unordered_map<std::string, QuizSession> sessions;
    std::mutex sessionsMutex;

    CROW_ROUTE(app, "/health")([] {
        return jsonResponse(200, {{"status", "ok"}, {"timestamp", nowIsoUtc()}});
    });

    CROW_ROUTE(app, "/api/quiz/generate").methods(crow::HTTPMethod::GET)([] {
        return jsonResponse(
            405,
            {{"error", "Method Not Allowed"},
             {"message", "Use POST /api/quiz/generate with JSON body: { topics:[], languages:[], domains:[] }"}});
    });

    CROW_ROUTE(app, "/api/quiz/generate").methods(crow::HTTPMethod::POST)(
        [&](const crow::request& req) {
            const auto bodyOpt = parseJsonBody(req);
            if (!bodyOpt.has_value()) {
                return jsonResponse(400, {{"error", "Invalid JSON body"}});
            }
            const json body = bodyOpt.value();

            std::vector<std::string> topics;
            std::vector<std::string> languages;
            std::vector<std::string> domains;
            int count = 5;

            const bool oldFormat = body.contains("topics") && body["topics"].is_array() &&
                                   body.contains("languages") && body["languages"].is_array() &&
                                   body.contains("domains") && body["domains"].is_array();

            if (oldFormat) {
                topics = body["topics"].get<std::vector<std::string>>();
                languages = body["languages"].get<std::vector<std::string>>();
                domains = body["domains"].get<std::vector<std::string>>();
            } else if (body.contains("domain") && body.contains("language")) {
                domains = {body.value("domain", "")};
                topics = domains;
                if (body["language"].is_string()) {
                    languages = splitCsv(body["language"].get<std::string>());
                } else if (body["language"].is_array()) {
                    languages = body["language"].get<std::vector<std::string>>();
                }
                count = std::max(1, body.value("count", 5));
            } else {
                return jsonResponse(
                    400,
                    {{"error",
                      "Missing required fields. Use either {topics, languages, domains} or {domain, language, count}"}});
            }

            if (domains.empty()) {
                domains.push_back("WebDevelopment");
            }
            if (languages.empty()) {
                languages.push_back("javascript");
            }

            const std::string selectedDomain = domains.front();
            auto questions = questionBank.generate(selectedDomain, languages, static_cast<size_t>(count));

            QuizSession session;
            session.quizId = generateQuizId();
            session.questions = std::move(questions);
            session.topics = topics;
            session.languages = languages;
            session.domains = domains;
            session.createdAt = nowIsoUtc();

            {
                std::lock_guard<std::mutex> lock(sessionsMutex);
                sessions[session.quizId] = session;
            }
            mongoClient.insertQuiz(session);

            json questionsForFrontend = json::array();
            for (const auto& q : session.questions) {
                questionsForFrontend.push_back(questionWithoutAnswer(q));
            }

            return jsonResponse(
                200,
                {{"quizId", session.quizId},
                 {"questions", questionsForFrontend},
                 {"totalQuestions", static_cast<int>(session.questions.size())},
                 {"aiModel",
                  {{"model", "CodeTantra-CppFallback-v1"},
                   {"version", "1.0.0"},
                   {"provider", "CrowEngine"},
                   {"generatedAt", nowIsoUtc()}}}});
        });

    CROW_ROUTE(app, "/api/quiz/submit").methods(crow::HTTPMethod::POST)(
        [&](const crow::request& req) {
            const auto bodyOpt = parseJsonBody(req);
            if (!bodyOpt.has_value()) {
                return jsonResponse(400, {{"error", "Invalid JSON body"}});
            }
            const json body = bodyOpt.value();

            const std::string quizId = body.value("quizId", "");
            if (quizId.empty() || !body.contains("answers") || !body["answers"].is_array()) {
                return jsonResponse(400, {{"error", "Missing required fields: quizId, answers"}});
            }

            QuizSession session;
            {
                std::lock_guard<std::mutex> lock(sessionsMutex);
                auto it = sessions.find(quizId);
                if (it == sessions.end()) {
                    return jsonResponse(404, {{"error", "Quiz not found"}});
                }
                session = it->second;
            }

            std::vector<int> answers;
            for (const auto& answer : body["answers"]) {
                if (answer.is_number_integer()) {
                    answers.push_back(answer.get<int>());
                } else {
                    answers.push_back(-1);
                }
            }

            int score = 0;
            json results = json::array();

            for (size_t i = 0; i < session.questions.size(); ++i) {
                const int userAnswer = i < answers.size() ? answers[i] : -1;
                const bool isCorrect = userAnswer == session.questions[i].correctAnswer;
                if (isCorrect) {
                    ++score;
                }
                results.push_back({
                    {"question", session.questions[i].question},
                    {"userAnswer", userAnswer},
                    {"correctAnswer", session.questions[i].correctAnswer},
                    {"isCorrect", isCorrect},
                    {"difficulty", session.questions[i].difficulty},
                });
            }

            const std::string skillLevel =
                getSkillLevel(score, static_cast<int>(session.questions.size()));
            const int percentage = session.questions.empty()
                                       ? 0
                                       : static_cast<int>(
                                             std::round((100.0 * score) / session.questions.size()));

            session.answers = std::move(answers);
            session.score = score;
            session.skillLevel = skillLevel;

            {
                std::lock_guard<std::mutex> lock(sessionsMutex);
                sessions[quizId] = session;
            }
            mongoClient.updateResult(session);

            return jsonResponse(
                200,
                {{"score", score},
                 {"totalQuestions", static_cast<int>(session.questions.size())},
                 {"percentage", percentage},
                 {"skillLevel", skillLevel},
                 {"recommendations", getRecommendations(skillLevel)},
                 {"results", results}});
        });

    CROW_ROUTE(app, "/api/quiz/result/<string>")([&](const std::string& quizId) {
        std::lock_guard<std::mutex> lock(sessionsMutex);
        auto it = sessions.find(quizId);
        if (it == sessions.end()) {
            return jsonResponse(404, {{"error", "Quiz not found"}});
        }

        const auto& quiz = it->second;
        return jsonResponse(200,
                            {{"score", quiz.score},
                             {"skillLevel", quiz.skillLevel},
                             {"topics", quiz.topics},
                             {"languages", quiz.languages},
                             {"createdAt", quiz.createdAt}});
    });

    CROW_ROUTE(app, "/api/github/issues")([&](const crow::request& req) {
        std::vector<std::string> languages;
        if (const char* language = req.url_params.get("language")) {
            languages.push_back(language);
        } else if (const char* languageList = req.url_params.get("languages")) {
            languages = splitCsv(languageList);
        }
        if (languages.empty()) {
            languages = {"javascript"};
        }

        const std::string skillLevel =
            req.url_params.get("skillLevel") ? req.url_params.get("skillLevel") : "beginner";

        const auto issues = githubService.getGoodFirstIssues(languages, skillLevel);

        return jsonResponse(200,
                            {{"success", true},
                             {"count", static_cast<int>(issues.size())},
                             {"languages", languages},
                             {"skillLevel", skillLevel},
                             {"issues", issues}});
    });

    CROW_ROUTE(app, "/api/results")([] {
        return jsonResponse(200,
                            {{"success", true},
                             {"message", "Legacy API - use /api/github/issues for GitHub data"},
                             {"redirect", "/api/github/issues?language=javascript"},
                             {"data",
                              {{{"id", 1},
                                {"title", "Sample Issue 1"},
                                {"score", 95},
                                {"url", "https://github.com/example/repo1"}},
                               {{"id", 2},
                                {"title", "Sample Issue 2"},
                                {"score", 87},
                                {"url", "https://github.com/example/repo2"}}}}});
    });

    auto serveHtml = [&](const std::string& filename) -> crow::response {
        const fs::path path = fs::path(staticRoot) / filename;
        const std::string content = fileToString(path);
        if (content.empty()) {
            return jsonResponse(404,
                                {{"error", "Page not found"},
                                 {"path", path.string()},
                                 {"message", "The requested page could not be found."}});
        }
        crow::response res(200);
        res.set_header("Content-Type", "text/html; charset=utf-8");
        res.body = content;
        return res;
    };

    CROW_ROUTE(app, "/")([&] { return serveHtml("index.html"); });
    CROW_ROUTE(app, "/frontend")([&] { return serveHtml("frontend.html"); });
    CROW_ROUTE(app, "/issues")([&] { return serveHtml("issues.html"); });
    CROW_ROUTE(app, "/quiz")([&] { return serveHtml("quiz-start.html"); });
    CROW_ROUTE(app, "/quiz-take")([&] { return serveHtml("quiz-wired.html"); });
    CROW_ROUTE(app, "/evaluation")([&] { return serveHtml("result.html"); });
    CROW_ROUTE(app, "/result")([&] { return serveHtml("result.html"); });

    CROW_ROUTE(app, "/<path>")([&](const crow::request& req, const std::string& path) {
        if (req.url.rfind("/api/", 0) == 0) {
            return jsonResponse(404, {{"error", "Route not found"}, {"path", req.url}});
        }

        const fs::path target = fs::path(staticRoot) / path;
        if (fs::exists(target) && fs::is_regular_file(target)) {
            crow::response res(200);
            res.body = fileToString(target);
            if (target.extension() == ".html") {
                res.set_header("Content-Type", "text/html; charset=utf-8");
            } else if (target.extension() == ".js") {
                res.set_header("Content-Type", "application/javascript; charset=utf-8");
            } else if (target.extension() == ".css") {
                res.set_header("Content-Type", "text/css; charset=utf-8");
            } else {
                res.set_header("Content-Type", "application/octet-stream");
            }
            return res;
        }

        return jsonResponse(
            404,
            {{"error", "Page not found"},
             {"path", req.url},
             {"message", "The requested page could not be found."},
             {"availableRoutes", {"/", "/quiz", "/quiz-take", "/result", "/health"}}});
    });

    std::cout << "\n========================================\n";
    std::cout << "IssueQuest C++ Crow Backend Running\n";
    std::cout << "========================================\n";
    std::cout << "Home:       http://localhost:" << port << "/\n";
    std::cout << "Quiz API:   http://localhost:" << port << "/api/quiz/generate\n";
    std::cout << "GitHub API: http://localhost:" << port << "/api/github/issues\n";
    std::cout << "Health:     http://localhost:" << port << "/health\n";
    std::cout << "========================================\n\n";

    app.port(port).multithreaded().run();
    return 0;
}
