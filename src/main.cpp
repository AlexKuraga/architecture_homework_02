#include <Poco/RandomStream.h>
#include <Poco/DateTimeFormatter.h>
#include <Poco/DigestEngine.h>
#include <Poco/Exception.h>
#include <Poco/JSON/Array.h>
#include <Poco/JSON/Object.h>
#include <Poco/JSON/Parser.h>
#include <Poco/JSON/Stringifier.h>
#include <Poco/Net/HTTPServer.h>
#include <Poco/Net/HTTPRequestHandler.h>
#include <Poco/Net/HTTPRequestHandlerFactory.h>
#include <Poco/Net/HTTPServerParams.h>
#include <Poco/Net/HTTPServerRequest.h>
#include <Poco/Net/HTTPServerResponse.h>
#include <Poco/Net/ServerSocket.h>
#include <Poco/SHA2Engine.h>
#include <Poco/URI.h>
#include <Poco/UUIDGenerator.h>
#include <Poco/Util/ServerApplication.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

using Poco::JSON::Array;
using Poco::JSON::Object;
using Poco::Net::HTTPRequestHandler;
using Poco::Net::HTTPRequestHandlerFactory;
using Poco::Net::HTTPServerRequest;
using Poco::Net::HTTPServerResponse;
using Poco::Net::HTTPResponse;

namespace {

std::string makeId() {
    return Poco::UUIDGenerator::defaultGenerator().createRandom().toString();
}

std::string nowIsoUtc() {
    return Poco::DateTimeFormatter::format(Poco::Timestamp(), "%Y-%m-%dT%H:%M:%SZ");
}

std::string lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

bool startsWith(const std::string& value, const std::string& prefix) {
    return value.rfind(prefix, 0) == 0;
}

bool containsSlash(const std::string& value) {
    return value.find('/') != std::string::npos;
}

bool isBlank(const std::string& value) {
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) { return std::isspace(ch); });
}

std::string maskToLowerPrefix(std::string mask) {
    mask = lower(mask);
    const auto star = mask.find('*');
    if (star != std::string::npos) {
        mask = mask.substr(0, star);
    }
    return mask;
}

bool matchMask(const std::string& value, const std::string& mask) {
    const std::string normalizedValue = lower(value);
    const std::string prefix = maskToLowerPrefix(mask);
    if (prefix.empty()) {
        return true;
    }
    return startsWith(normalizedValue, prefix);
}

std::string sha256Hex(const std::string& value) {
    Poco::SHA2Engine engine(Poco::SHA2Engine::SHA_256);
    engine.update(value);
    return Poco::DigestEngine::digestToHex(engine.digest());
}

std::string randomHex(std::size_t bytes) {
    Poco::RandomInputStream randomStream;
    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(bytes * 2);
    for (std::size_t i = 0; i < bytes; ++i) {
        char c = 0;
        randomStream.read(&c, 1);
        const auto b = static_cast<unsigned char>(c);
        out.push_back(hex[(b >> 4) & 0x0f]);
        out.push_back(hex[b & 0x0f]);
    }
    return out;
}

std::size_t decodedBase64Size(const std::string& base64) {
    if (base64.empty()) return 0;
    std::size_t padding = 0;
    if (!base64.empty() && base64.back() == '=') padding++;
    if (base64.size() > 1 && base64[base64.size() - 2] == '=') padding++;
    return (base64.size() * 3) / 4 - padding;
}

bool looksLikeBase64(const std::string& value) {
    if (value.size() % 4 != 0) return false;
    bool padding = false;
    for (char ch : value) {
        const bool valid = std::isalnum(static_cast<unsigned char>(ch)) || ch == '+' || ch == '/' || ch == '=';
        if (!valid) return false;
        if (ch == '=') {
            padding = true;
        } else if (padding) {
            return false;
        }
    }
    return true;
}

Object::Ptr jsonObject() {
    return new Object();
}

Array::Ptr jsonArray() {
    return new Array();
}

std::string toJson(const Poco::JSON::Object::Ptr& object) {
    std::ostringstream out;
    object->stringify(out, 2);
    return out.str();
}

std::string toJson(const Poco::JSON::Array::Ptr& array) {
    std::ostringstream out;
    array->stringify(out, 2);
    return out.str();
}

Object::Ptr errorBody(const std::string& code, const std::string& message, const std::string& details = "") {
    auto body = jsonObject();
    body->set("code", code);
    body->set("message", message);
    if (!details.empty()) {
        body->set("details", details);
    }
    return body;
}

void sendJson(HTTPServerResponse& response, HTTPResponse::HTTPStatus status, const Poco::JSON::Object::Ptr& body) {
    response.setStatusAndReason(status);
    response.setContentType("application/json; charset=utf-8");
    std::ostream& out = response.send();
    out << toJson(body);
}

void sendJson(HTTPServerResponse& response, HTTPResponse::HTTPStatus status, const Poco::JSON::Array::Ptr& body) {
    response.setStatusAndReason(status);
    response.setContentType("application/json; charset=utf-8");
    std::ostream& out = response.send();
    out << toJson(body);
}

void sendError(HTTPServerResponse& response,
               HTTPResponse::HTTPStatus status,
               const std::string& code,
               const std::string& message,
               const std::string& details = "") {
    sendJson(response, status, errorBody(code, message, details));
}

void sendNoContent(HTTPServerResponse& response) {
    response.setStatusAndReason(HTTPResponse::HTTP_NO_CONTENT);
    response.send();
}

bool requireJsonContentType(HTTPServerRequest& request, HTTPServerResponse& response) {
    const std::string contentType = request.getContentType();
    if (!startsWith(contentType, "application/json")) {
        sendError(response,
                  HTTPResponse::HTTP_UNSUPPORTED_MEDIA_TYPE,
                  "UNSUPPORTED_MEDIA_TYPE",
                  "Content-Type must be application/json");
        return false;
    }
    return true;
}

std::optional<Object::Ptr> parseJsonBody(HTTPServerRequest& request, HTTPServerResponse& response) {
    try {
        Poco::JSON::Parser parser;
        const auto result = parser.parse(request.stream());
        auto object = result.extract<Object::Ptr>();
        if (!object) {
            sendError(response, HTTPResponse::HTTP_BAD_REQUEST, "BAD_JSON", "Request body must be a JSON object");
            return std::nullopt;
        }
        return object;
    } catch (const Poco::Exception& ex) {
        sendError(response, HTTPResponse::HTTP_BAD_REQUEST, "BAD_JSON", "Malformed JSON", ex.displayText());
        return std::nullopt;
    } catch (const std::exception& ex) {
        sendError(response, HTTPResponse::HTTP_BAD_REQUEST, "BAD_JSON", "Malformed JSON", ex.what());
        return std::nullopt;
    }
}

std::string requiredString(const Object::Ptr& object, const std::string& key) {
    if (!object->has(key)) {
        throw std::invalid_argument("Missing required field: " + key);
    }
    const std::string value = object->getValue<std::string>(key);
    if (value.empty() || isBlank(value)) {
        throw std::invalid_argument("Field must be non-empty: " + key);
    }
    return value;
}

std::optional<std::string> optionalString(const Object::Ptr& object, const std::string& key) {
    if (!object->has(key) || object->isNull(key)) {
        return std::nullopt;
    }
    return object->getValue<std::string>(key);
}

std::map<std::string, std::string> queryMap(const Poco::URI& uri) {
    std::map<std::string, std::string> result;
    for (const auto& pair : uri.getQueryParameters()) {
        result[pair.first] = pair.second;
    }
    return result;
}

struct User {
    std::string id;
    std::string login;
    std::string passwordSalt;
    std::string passwordHash;
    std::string firstName;
    std::string lastName;
    std::string createdAt;
};

struct Folder {
    std::string id;
    std::string name;
    std::optional<std::string> parentFolderId;
    std::string ownerUserId;
    std::string createdAt;
};

struct FileEntity {
    std::string id;
    std::string folderId;
    std::string name;
    std::string mediaType;
    std::string contentBase64;
    std::size_t sizeBytes;
    std::string createdAt;
};

Object::Ptr userToDto(const User& user) {
    auto obj = jsonObject();
    obj->set("id", user.id);
    obj->set("login", user.login);
    obj->set("firstName", user.firstName);
    obj->set("lastName", user.lastName);
    obj->set("createdAt", user.createdAt);
    return obj;
}

Object::Ptr folderToDto(const Folder& folder) {
    auto obj = jsonObject();
    obj->set("id", folder.id);
    obj->set("name", folder.name);
    if (folder.parentFolderId.has_value()) {
        obj->set("parentFolderId", folder.parentFolderId.value());
    } else {
        obj->set("parentFolderId", Poco::Dynamic::Var());
    }
    obj->set("ownerUserId", folder.ownerUserId);
    obj->set("createdAt", folder.createdAt);
    return obj;
}

Object::Ptr fileToDto(const FileEntity& file) {
    auto obj = jsonObject();
    obj->set("id", file.id);
    obj->set("folderId", file.folderId);
    obj->set("name", file.name);
    obj->set("mediaType", file.mediaType);
    obj->set("sizeBytes", static_cast<Poco::UInt64>(file.sizeBytes));
    obj->set("contentBase64", file.contentBase64);
    obj->set("createdAt", file.createdAt);
    return obj;
}

class InMemoryStore {
public:
    enum class CreateResult { Created, DuplicateLogin, InvalidParent, DuplicateFolderName, DuplicateFileName };
    enum class DeleteFolderResult { Deleted, NotFound, NotOwner, NotEmpty };

    CreateResult createUser(const std::string& login,
                            const std::string& password,
                            const std::string& firstName,
                            const std::string& lastName,
                            User& created) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (loginToUserId_.count(login) != 0) {
            return CreateResult::DuplicateLogin;
        }
        const std::string salt = randomHex(16);
        User user;
        user.id = makeId();
        user.login = login;
        user.passwordSalt = salt;
        user.passwordHash = sha256Hex(password + salt);
        user.firstName = firstName;
        user.lastName = lastName;
        user.createdAt = nowIsoUtc();
        users_[user.id] = user;
        loginToUserId_[login] = user.id;
        created = user;
        return CreateResult::Created;
    }

    std::optional<User> findUserByLogin(const std::string& login) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = loginToUserId_.find(login);
        if (it == loginToUserId_.end()) return std::nullopt;
        return users_.at(it->second);
    }

    std::vector<User> searchUsers(const std::optional<std::string>& login,
                                  const std::optional<std::string>& firstNameMask,
                                  const std::optional<std::string>& lastNameMask) const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<User> result;
        for (const auto& entry : users_) {
            const User& user = entry.second;
            if (login.has_value() && user.login != login.value()) continue;
            if (firstNameMask.has_value() && !matchMask(user.firstName, firstNameMask.value())) continue;
            if (lastNameMask.has_value() && !matchMask(user.lastName, lastNameMask.value())) continue;
            result.push_back(user);
        }
        std::sort(result.begin(), result.end(), [](const User& a, const User& b) { return a.login < b.login; });
        return result;
    }

    bool verifyPassword(const std::string& login, const std::string& password, User& user) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = loginToUserId_.find(login);
        if (it == loginToUserId_.end()) return false;
        const User& found = users_.at(it->second);
        if (sha256Hex(password + found.passwordSalt) != found.passwordHash) return false;
        user = found;
        return true;
    }

    std::string createSession(const std::string& userId) {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::string token = randomHex(32);
        sessions_[token] = userId;
        return token;
    }

    std::optional<std::string> userIdByToken(const std::string& token) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = sessions_.find(token);
        if (it == sessions_.end()) return std::nullopt;
        return it->second;
    }

    CreateResult createFolder(const std::string& ownerUserId,
                              const std::string& name,
                              const std::optional<std::string>& parentFolderId,
                              Folder& created) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (parentFolderId.has_value()) {
            const auto parent = folders_.find(parentFolderId.value());
            if (parent == folders_.end() || parent->second.ownerUserId != ownerUserId) {
                return CreateResult::InvalidParent;
            }
        }
        for (const auto& entry : folders_) {
            const Folder& folder = entry.second;
            const bool sameParent = folder.parentFolderId == parentFolderId;
            if (folder.ownerUserId == ownerUserId && sameParent && folder.name == name) {
                return CreateResult::DuplicateFolderName;
            }
        }
        Folder folder;
        folder.id = makeId();
        folder.name = name;
        folder.parentFolderId = parentFolderId;
        folder.ownerUserId = ownerUserId;
        folder.createdAt = nowIsoUtc();
        folders_[folder.id] = folder;
        created = folder;
        return CreateResult::Created;
    }

    std::vector<Folder> listFolders(const std::string& ownerUserId) const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<Folder> result;
        for (const auto& entry : folders_) {
            if (entry.second.ownerUserId == ownerUserId) {
                result.push_back(entry.second);
            }
        }
        std::sort(result.begin(), result.end(), [](const Folder& a, const Folder& b) { return a.name < b.name; });
        return result;
    }

    CreateResult createFile(const std::string& ownerUserId,
                            const std::string& folderId,
                            const std::string& name,
                            const std::string& mediaType,
                            const std::string& contentBase64,
                            FileEntity& created) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto folder = folders_.find(folderId);
        if (folder == folders_.end() || folder->second.ownerUserId != ownerUserId) {
            return CreateResult::InvalidParent;
        }
        const auto key = folderId + "/" + name;
        if (fileKeyToId_.count(key) != 0) {
            return CreateResult::DuplicateFileName;
        }
        FileEntity file;
        file.id = makeId();
        file.folderId = folderId;
        file.name = name;
        file.mediaType = mediaType;
        file.contentBase64 = contentBase64;
        file.sizeBytes = decodedBase64Size(contentBase64);
        file.createdAt = nowIsoUtc();
        files_[file.id] = file;
        fileKeyToId_[key] = file.id;
        created = file;
        return CreateResult::Created;
    }

    std::optional<FileEntity> getFile(const std::string& ownerUserId,
                                      const std::string& folderId,
                                      const std::string& fileName) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto folder = folders_.find(folderId);
        if (folder == folders_.end() || folder->second.ownerUserId != ownerUserId) {
            return std::nullopt;
        }
        const auto key = folderId + "/" + fileName;
        const auto fileId = fileKeyToId_.find(key);
        if (fileId == fileKeyToId_.end()) return std::nullopt;
        return files_.at(fileId->second);
    }

    std::vector<FileEntity> getFilesByName(const std::string& ownerUserId, const std::string& fileName) const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<FileEntity> result;
        for (const auto& entry : files_) {
            const FileEntity& file = entry.second;
            const auto folder = folders_.find(file.folderId);
            if (folder != folders_.end() && folder->second.ownerUserId == ownerUserId && file.name == fileName) {
                result.push_back(file);
            }
        }
        return result;
    }

    bool deleteFile(const std::string& ownerUserId, const std::string& folderId, const std::string& fileName) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto folder = folders_.find(folderId);
        if (folder == folders_.end() || folder->second.ownerUserId != ownerUserId) {
            return false;
        }
        const auto key = folderId + "/" + fileName;
        const auto fileId = fileKeyToId_.find(key);
        if (fileId == fileKeyToId_.end()) return false;
        files_.erase(fileId->second);
        fileKeyToId_.erase(fileId);
        return true;
    }

    DeleteFolderResult deleteFolder(const std::string& ownerUserId, const std::string& folderId) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto folder = folders_.find(folderId);
        if (folder == folders_.end()) return DeleteFolderResult::NotFound;
        if (folder->second.ownerUserId != ownerUserId) return DeleteFolderResult::NotOwner;
        for (const auto& entry : files_) {
            if (entry.second.folderId == folderId) return DeleteFolderResult::NotEmpty;
        }
        for (const auto& entry : folders_) {
            if (entry.second.parentFolderId.has_value() && entry.second.parentFolderId.value() == folderId) {
                return DeleteFolderResult::NotEmpty;
            }
        }
        folders_.erase(folder);
        return DeleteFolderResult::Deleted;
    }

private:
    mutable std::mutex mutex_;
    std::unordered_map<std::string, User> users_;
    std::unordered_map<std::string, std::string> loginToUserId_;
    std::unordered_map<std::string, Folder> folders_;
    std::unordered_map<std::string, FileEntity> files_;
    std::unordered_map<std::string, std::string> fileKeyToId_;
    std::unordered_map<std::string, std::string> sessions_;
};

class ApiHandler : public HTTPRequestHandler {
public:
    explicit ApiHandler(InMemoryStore& store) : store_(store) {}

    void handleRequest(HTTPServerRequest& request, HTTPServerResponse& response) override {
        response.set("Access-Control-Allow-Origin", "*");
        response.set("Access-Control-Allow-Headers", "Authorization, Content-Type");
        response.set("Access-Control-Allow-Methods", "GET, POST, DELETE, OPTIONS");

        if (request.getMethod() == "OPTIONS") {
            sendNoContent(response);
            return;
        }

        try {
            Poco::URI uri(request.getURI());
            std::vector<std::string> segments;
            uri.getPathSegments(segments);
            dispatch(request, response, uri, segments);
        } catch (const Poco::Exception& ex) {
            sendError(response, HTTPResponse::HTTP_INTERNAL_SERVER_ERROR, "INTERNAL_ERROR", "Internal server error", ex.displayText());
        } catch (const std::exception& ex) {
            sendError(response, HTTPResponse::HTTP_INTERNAL_SERVER_ERROR, "INTERNAL_ERROR", "Internal server error", ex.what());
        }
    }

private:
    void dispatch(HTTPServerRequest& request,
                  HTTPServerResponse& response,
                  const Poco::URI& uri,
                  const std::vector<std::string>& segments) {
        const std::string method = request.getMethod();

        if (method == "GET" && segments.empty()) {
            auto body = jsonObject();
            body->set("service", "file-storage-api");
            body->set("status", "ok");
            sendJson(response, HTTPResponse::HTTP_OK, body);
            return;
        }

        if (method == "POST" && segments.size() == 1 && segments[0] == "users") {
            createUser(request, response);
            return;
        }

        if (method == "POST" && segments.size() == 2 && segments[0] == "auth" && segments[1] == "login") {
            login(request, response);
            return;
        }

        if (method == "GET" && segments.size() == 1 && segments[0] == "users") {
            searchUsers(request, response, uri);
            return;
        }

        if (method == "POST" && segments.size() == 1 && segments[0] == "folders") {
            createFolder(request, response);
            return;
        }

        if (method == "GET" && segments.size() == 1 && segments[0] == "folders") {
            listFolders(request, response);
            return;
        }

        if (method == "POST" && segments.size() == 3 && segments[0] == "folders" && segments[2] == "files") {
            createFile(request, response, segments[1]);
            return;
        }

        if (method == "GET" && segments.size() == 4 && segments[0] == "folders" && segments[2] == "files") {
            getFile(request, response, segments[1], segments[3]);
            return;
        }

        if (method == "DELETE" && segments.size() == 4 && segments[0] == "folders" && segments[2] == "files") {
            deleteFile(request, response, segments[1], segments[3]);
            return;
        }

        if (method == "DELETE" && segments.size() == 2 && segments[0] == "folders") {
            deleteFolder(request, response, segments[1]);
            return;
        }

        if (method == "GET" && segments.size() == 1 && segments[0] == "files") {
            getFilesByName(request, response, uri);
            return;
        }

        sendError(response, HTTPResponse::HTTP_NOT_FOUND, "NOT_FOUND", "Endpoint not found");
    }

    std::optional<std::string> requireAuth(HTTPServerRequest& request, HTTPServerResponse& response) const {
        const std::string prefix = "Bearer ";
        const std::string header = request.get("Authorization", "");
        if (!startsWith(header, prefix)) {
            response.set("WWW-Authenticate", "Bearer realm=\"file-storage-api\"");
            sendError(response, HTTPResponse::HTTP_UNAUTHORIZED, "UNAUTHORIZED", "Missing bearer token");
            return std::nullopt;
        }
        const std::string token = header.substr(prefix.size());
        const auto userId = store_.userIdByToken(token);
        if (!userId.has_value()) {
            response.set("WWW-Authenticate", "Bearer realm=\"file-storage-api\", error=\"invalid_token\"");
            sendError(response, HTTPResponse::HTTP_UNAUTHORIZED, "UNAUTHORIZED", "Invalid bearer token");
            return std::nullopt;
        }
        return userId;
    }

    void createUser(HTTPServerRequest& request, HTTPServerResponse& response) {
        if (!requireJsonContentType(request, response)) return;
        const auto body = parseJsonBody(request, response);
        if (!body.has_value()) return;
        try {
            const std::string login = requiredString(body.value(), "login");
            const std::string password = requiredString(body.value(), "password");
            const std::string firstName = requiredString(body.value(), "firstName");
            const std::string lastName = requiredString(body.value(), "lastName");
            if (login.size() < 3 || password.size() < 6) {
                sendError(response, HTTPResponse::HTTP_UNPROCESSABLE_ENTITY, "VALIDATION_ERROR", "Login must contain at least 3 characters; password must contain at least 6 characters");
                return;
            }
            User user;
            const auto result = store_.createUser(login, password, firstName, lastName, user);
            if (result == InMemoryStore::CreateResult::DuplicateLogin) {
                sendError(response, HTTPResponse::HTTP_CONFLICT, "DUPLICATE_LOGIN", "User with this login already exists");
                return;
            }
            response.set("Location", "/users?login=" + login);
            sendJson(response, HTTPResponse::HTTP_CREATED, userToDto(user));
        } catch (const std::invalid_argument& ex) {
            sendError(response, HTTPResponse::HTTP_UNPROCESSABLE_ENTITY, "VALIDATION_ERROR", ex.what());
        }
    }

    void login(HTTPServerRequest& request, HTTPServerResponse& response) {
        if (!requireJsonContentType(request, response)) return;
        const auto body = parseJsonBody(request, response);
        if (!body.has_value()) return;
        try {
            const std::string loginValue = requiredString(body.value(), "login");
            const std::string password = requiredString(body.value(), "password");
            User user;
            if (!store_.verifyPassword(loginValue, password, user)) {
                response.set("WWW-Authenticate", "Bearer realm=\"file-storage-api\"");
                sendError(response, HTTPResponse::HTTP_UNAUTHORIZED, "BAD_CREDENTIALS", "Invalid login or password");
                return;
            }
            const std::string token = store_.createSession(user.id);
            auto result = jsonObject();
            result->set("accessToken", token);
            result->set("tokenType", "Bearer");
            result->set("user", userToDto(user));
            sendJson(response, HTTPResponse::HTTP_OK, result);
        } catch (const std::invalid_argument& ex) {
            sendError(response, HTTPResponse::HTTP_UNPROCESSABLE_ENTITY, "VALIDATION_ERROR", ex.what());
        }
    }

    void searchUsers(HTTPServerRequest& request, HTTPServerResponse& response, const Poco::URI& uri) {
        const auto userId = requireAuth(request, response);
        if (!userId.has_value()) return;
        (void)userId;

        const auto query = queryMap(uri);
        std::optional<std::string> loginValue;
        std::optional<std::string> firstNameMask;
        std::optional<std::string> lastNameMask;
        if (query.count("login") != 0) loginValue = query.at("login");
        if (query.count("firstNameMask") != 0) firstNameMask = query.at("firstNameMask");
        if (query.count("lastNameMask") != 0) lastNameMask = query.at("lastNameMask");
        if (!loginValue.has_value() && !firstNameMask.has_value() && !lastNameMask.has_value()) {
            sendError(response, HTTPResponse::HTTP_BAD_REQUEST, "BAD_QUERY", "Use login or firstNameMask/lastNameMask query parameters");
            return;
        }

        auto result = jsonArray();
        for (const auto& user : store_.searchUsers(loginValue, firstNameMask, lastNameMask)) {
            result->add(userToDto(user));
        }
        sendJson(response, HTTPResponse::HTTP_OK, result);
    }

    void createFolder(HTTPServerRequest& request, HTTPServerResponse& response) {
        const auto userId = requireAuth(request, response);
        if (!userId.has_value()) return;
        if (!requireJsonContentType(request, response)) return;
        const auto body = parseJsonBody(request, response);
        if (!body.has_value()) return;
        try {
            const std::string name = requiredString(body.value(), "name");
            if (containsSlash(name)) {
                sendError(response, HTTPResponse::HTTP_UNPROCESSABLE_ENTITY, "VALIDATION_ERROR", "Folder name must not contain '/'");
                return;
            }
            const auto parentFolderId = optionalString(body.value(), "parentFolderId");
            Folder folder;
            const auto result = store_.createFolder(userId.value(), name, parentFolderId, folder);
            if (result == InMemoryStore::CreateResult::InvalidParent) {
                sendError(response, HTTPResponse::HTTP_NOT_FOUND, "PARENT_FOLDER_NOT_FOUND", "Parent folder not found");
                return;
            }
            if (result == InMemoryStore::CreateResult::DuplicateFolderName) {
                sendError(response, HTTPResponse::HTTP_CONFLICT, "DUPLICATE_FOLDER", "Folder with this name already exists in this parent folder");
                return;
            }
            response.set("Location", "/folders/" + folder.id);
            sendJson(response, HTTPResponse::HTTP_CREATED, folderToDto(folder));
        } catch (const std::invalid_argument& ex) {
            sendError(response, HTTPResponse::HTTP_UNPROCESSABLE_ENTITY, "VALIDATION_ERROR", ex.what());
        }
    }

    void listFolders(HTTPServerRequest& request, HTTPServerResponse& response) {
        const auto userId = requireAuth(request, response);
        if (!userId.has_value()) return;
        auto result = jsonArray();
        for (const auto& folder : store_.listFolders(userId.value())) {
            result->add(folderToDto(folder));
        }
        sendJson(response, HTTPResponse::HTTP_OK, result);
    }

    void createFile(HTTPServerRequest& request, HTTPServerResponse& response, const std::string& folderId) {
        const auto userId = requireAuth(request, response);
        if (!userId.has_value()) return;
        if (!requireJsonContentType(request, response)) return;
        const auto body = parseJsonBody(request, response);
        if (!body.has_value()) return;
        try {
            const std::string name = requiredString(body.value(), "name");
            const std::string mediaType = requiredString(body.value(), "mediaType");
            const std::string contentBase64 = requiredString(body.value(), "contentBase64");
            if (containsSlash(name)) {
                sendError(response, HTTPResponse::HTTP_UNPROCESSABLE_ENTITY, "VALIDATION_ERROR", "File name must not contain '/'");
                return;
            }
            if (!looksLikeBase64(contentBase64)) {
                sendError(response, HTTPResponse::HTTP_UNPROCESSABLE_ENTITY, "VALIDATION_ERROR", "contentBase64 is not valid base64 syntax");
                return;
            }
            FileEntity file;
            const auto result = store_.createFile(userId.value(), folderId, name, mediaType, contentBase64, file);
            if (result == InMemoryStore::CreateResult::InvalidParent) {
                sendError(response, HTTPResponse::HTTP_NOT_FOUND, "FOLDER_NOT_FOUND", "Folder not found");
                return;
            }
            if (result == InMemoryStore::CreateResult::DuplicateFileName) {
                sendError(response, HTTPResponse::HTTP_CONFLICT, "DUPLICATE_FILE", "File with this name already exists in this folder");
                return;
            }
            response.set("Location", "/folders/" + folderId + "/files/" + name);
            sendJson(response, HTTPResponse::HTTP_CREATED, fileToDto(file));
        } catch (const std::invalid_argument& ex) {
            sendError(response, HTTPResponse::HTTP_UNPROCESSABLE_ENTITY, "VALIDATION_ERROR", ex.what());
        }
    }

    void getFile(HTTPServerRequest& request, HTTPServerResponse& response, const std::string& folderId, const std::string& fileName) {
        const auto userId = requireAuth(request, response);
        if (!userId.has_value()) return;
        const auto file = store_.getFile(userId.value(), folderId, fileName);
        if (!file.has_value()) {
            sendError(response, HTTPResponse::HTTP_NOT_FOUND, "FILE_NOT_FOUND", "File not found");
            return;
        }
        sendJson(response, HTTPResponse::HTTP_OK, fileToDto(file.value()));
    }

    void getFilesByName(HTTPServerRequest& request, HTTPServerResponse& response, const Poco::URI& uri) {
        const auto userId = requireAuth(request, response);
        if (!userId.has_value()) return;
        const auto query = queryMap(uri);
        if (query.count("name") == 0 || query.at("name").empty()) {
            sendError(response, HTTPResponse::HTTP_BAD_REQUEST, "BAD_QUERY", "Query parameter 'name' is required");
            return;
        }
        auto result = jsonArray();
        for (const auto& file : store_.getFilesByName(userId.value(), query.at("name"))) {
            result->add(fileToDto(file));
        }
        sendJson(response, HTTPResponse::HTTP_OK, result);
    }

    void deleteFile(HTTPServerRequest& request, HTTPServerResponse& response, const std::string& folderId, const std::string& fileName) {
        const auto userId = requireAuth(request, response);
        if (!userId.has_value()) return;
        if (!store_.deleteFile(userId.value(), folderId, fileName)) {
            sendError(response, HTTPResponse::HTTP_NOT_FOUND, "FILE_NOT_FOUND", "File not found");
            return;
        }
        sendNoContent(response);
    }

    void deleteFolder(HTTPServerRequest& request, HTTPServerResponse& response, const std::string& folderId) {
        const auto userId = requireAuth(request, response);
        if (!userId.has_value()) return;
        const auto result = store_.deleteFolder(userId.value(), folderId);
        if (result == InMemoryStore::DeleteFolderResult::NotFound || result == InMemoryStore::DeleteFolderResult::NotOwner) {
            sendError(response, HTTPResponse::HTTP_NOT_FOUND, "FOLDER_NOT_FOUND", "Folder not found");
            return;
        }
        if (result == InMemoryStore::DeleteFolderResult::NotEmpty) {
            sendError(response, HTTPResponse::HTTP_CONFLICT, "FOLDER_NOT_EMPTY", "Folder contains files or child folders");
            return;
        }
        sendNoContent(response);
    }

    InMemoryStore& store_;
};

class ApiHandlerFactory : public HTTPRequestHandlerFactory {
public:
    explicit ApiHandlerFactory(InMemoryStore& store) : store_(store) {}

    HTTPRequestHandler* createRequestHandler(const HTTPServerRequest&) override {
        return new ApiHandler(store_);
    }

private:
    InMemoryStore& store_;
};

class FileStorageApplication : public Poco::Util::ServerApplication {
protected:
    int main(const std::vector<std::string>&) override {
        const int port = config().getInt("server.port", envPort());
        Poco::Net::ServerSocket socket(port);
        auto* params = new Poco::Net::HTTPServerParams();
        params->setMaxQueued(100);
        params->setMaxThreads(16);

        Poco::Net::HTTPServer server(new ApiHandlerFactory(store_), socket, params);
        server.start();
        logger().information("File Storage API started on port " + std::to_string(port));
        waitForTerminationRequest();
        server.stop();
        return Application::EXIT_OK;
    }

private:
    static int envPort() {
        const char* value = std::getenv("PORT");
        if (!value) return 8080;
        try {
            return std::stoi(value);
        } catch (...) {
            return 8080;
        }
    }

    InMemoryStore store_;
};

} // namespace

int main(int argc, char** argv) {
    FileStorageApplication app;
    return app.run(argc, argv);
}
