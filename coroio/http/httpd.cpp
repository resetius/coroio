#include "httpd.hpp"

#include <charconv>
#include <stdexcept>
#include <system_error>

namespace NNet
{

namespace {

const std::unordered_map<int, std::string_view> kHttpReasons = {
    {200, "OK"}, {201, "Created"}, {204, "No Content"},
    {301, "Moved Permanently"}, {302, "Found"}, {304, "Not Modified"},
    {400, "Bad Request"}, {401, "Unauthorized"}, {403, "Forbidden"},
    {404, "Not Found"}, {405, "Method Not Allowed"}, {408, "Request Timeout"},
    {409, "Conflict"}, {413, "Payload Too Large"}, {422, "Unprocessable Entity"},
    {429, "Too Many Requests"},
    {500, "Internal Server Error"}, {501, "Not Implemented"},
    {502, "Bad Gateway"}, {503, "Service Unavailable"},
};

std::string UrlDecode(const std::string& str) {
    std::string result;
    result.reserve(str.size());

    for (size_t i = 0; i < str.size(); ++i) {
        if (str[i] == '%' && i + 2 < str.size()) {
            char hex[3] = { str[i + 1], str[i + 2], 0 };
            char decodedChar = static_cast<char>(std::strtol(hex, nullptr, 16));
            result += decodedChar;
            i += 2;
        } else if (str[i] == '+') {
            result += ' ';
        } else {
            result += str[i];
        }
    }

    return result;
}

// RFC 9110: a field name is a token (section 5.1); a value has no CR, LF or NUL (section 5.5).
bool IsTokenChar(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
        || std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
}

// Header or trailer field lines, each ending with CRLF.
void AppendFields(std::string& out, const TResponseHeaders& fields) {
    for (const auto& [name, value] : fields) {
        if (name.empty() || !std::all_of(name.begin(), name.end(), IsTokenChar)) {
            throw std::invalid_argument("invalid HTTP field name: '" + name + "'");
        }
        if (value.find_first_of(std::string_view("\r\n\0", 3)) != std::string::npos) {
            throw std::invalid_argument("invalid HTTP field value of " + name);
        }
        out += name + ": " + value + "\r\n";
    }
}

// Parses the whole field as a number; trailing SP/HTAB (OWS) is allowed.
size_t ParseSize(std::string_view text, int base, const char* what) {
    size_t end = text.find_last_not_of(" \t");
    text = text.substr(0, end == std::string_view::npos ? 0 : end + 1);
    size_t value = 0;
    auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value, base);
    if (ec != std::errc() || ptr != text.data() + text.size()) {
        throw std::runtime_error(std::string("Invalid ") + what);
    }
    return value;
}

} // namespace

TUri::TUri(const std::string& uriStr) {
    Parse(uriStr);
}

void TUri::Parse(const std::string& uriStr) {
    size_t pathEnd = uriStr.find_first_of("?#");
    Path_ = UrlDecode(uriStr.substr(0, pathEnd));

    if (pathEnd != std::string::npos) {
        if (uriStr[pathEnd] == '?') {
            size_t queryEnd = uriStr.find('#', pathEnd);
            std::string queryStr = uriStr.substr(pathEnd + 1,
                queryEnd == std::string::npos ? std::string::npos : queryEnd - pathEnd - 1);

            size_t pos = 0;
            while (pos < queryStr.size()) {
                size_t ampPos = queryStr.find('&', pos);
                std::string param = queryStr.substr(pos, ampPos - pos);
                size_t eqPos = param.find('=');
                if (eqPos != std::string::npos) {
                    std::string name = UrlDecode(param.substr(0, eqPos));
                    std::string value = UrlDecode(param.substr(eqPos + 1));
                    QueryParameters_[name] = value;
                } else {
                    std::string name = UrlDecode(param);
                    QueryParameters_[name] = "";
                }
                if (ampPos == std::string::npos) {
                    break;
                }
                pos = ampPos + 1;
            }

            if (queryEnd != std::string::npos) {
                Fragment_ = UrlDecode(uriStr.substr(queryEnd + 1));
            }
        } else if (uriStr[pathEnd] == '#') {
            Fragment_ = UrlDecode(uriStr.substr(pathEnd + 1));
        }
    }
}

const std::string& TUri::Fragment() const {
    return Fragment_;
}

const std::map<std::string, std::string>& TUri::QueryParameters() const {
    return QueryParameters_;
}

const std::string& TUri::Path() const {
    return Path_;
}


TRequest::TRequest(std::string&& header,
    std::function<TFuture<ssize_t>(char*, size_t)> bodyReader,
    std::function<TFuture<std::string>()> chunkHeaderReader,
    std::function<TFuture<void>()> hangUpWaiter)
    : Header_(std::move(header))
    , BodyReader_(std::move(bodyReader))
    , ChunkHeaderReader_(std::move(chunkHeaderReader))
    , HangUpWaiter_(std::move(hangUpWaiter))
{
    // Parse the request line and headers
    ParseRequestLine();
    ParseHeaders();
}

void TRequest::ParseRequestLine() {
    size_t lineEnd = Header_.find("\r\n");
    if (lineEnd == std::string::npos) {
        throw std::runtime_error("Invalid HTTP request: no request line");
    }
    HeaderStartPos_ = lineEnd + 2;

    std::string_view requestLine(Header_.data(), lineEnd);
    size_t methodEnd = requestLine.find(' ');
    if (methodEnd == std::string::npos) {
        throw std::runtime_error("Invalid HTTP request: no method");
    }
    Method_ = requestLine.substr(0, methodEnd);

    size_t uriStart = methodEnd + 1;
    size_t uriEnd = requestLine.find(' ', uriStart);
    if (uriEnd == std::string::npos) {
        throw std::runtime_error("Invalid HTTP request: no URI");
    }
    Uri_ = TUri(std::string(requestLine.substr(uriStart, uriEnd - uriStart)));

    size_t versionStart = uriEnd + 1;
    if (versionStart >= requestLine.size()) {
        throw std::runtime_error("Invalid HTTP request: no version");
    }
    Version_ = requestLine.substr(versionStart);
}

void TRequest::ParseHeaders() {
    size_t pos = HeaderStartPos_;
    while (pos < Header_.size()) {
        size_t lineEnd = std::string_view(Header_.data() + pos,
            Header_.size() - pos).find("\r\n");
        if (lineEnd == std::string::npos) {
            break;
        }
        std::string_view headerLine(Header_.data() + pos, lineEnd);
        size_t colonPos = headerLine.find(':');
        if (colonPos != std::string::npos) {
            std::string_view name = headerLine.substr(0, colonPos);
            std::string_view value = headerLine.substr(colonPos + 1);
            // Trim leading spaces from value
            while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
                value.remove_prefix(1);
            }
            Headers_[name] = value;
        }
        pos += lineEnd + 2;
    }

    auto maybeContentLength = Headers_.find("Content-Length");;
    if (maybeContentLength != Headers_.end()) {
        ContentLength_ = ParseSize(maybeContentLength->second, 10, "Content-Length");
        HasBody_ = ContentLength_ > 0;
    }

    auto maybeChunked = Headers_.find("Transfer-Encoding");;
    if (maybeChunked != Headers_.end()) {
        if (maybeChunked->second == "chunked") {
            Chunked_ = true;
        }
    }
}

const THeaders& TRequest::Headers() const {
    return Headers_;
}

TFuture<void> TRequest::WaitHangUp() {
    if (!HangUpWaiter_) {
        throw std::system_error(std::make_error_code(std::errc::operation_not_supported),
            "the request has no hang-up waiter");
    }
    co_await HangUpWaiter_();
}

bool TRequest::RequireConnectionClose() const {
    auto connectionHeader = Headers_.find("Connection");
    if (connectionHeader != Headers_.end()) {
        if (connectionHeader->second == "close") {
            return true;
        }
    }
    if (Version_ == "HTTP/1.0") {
        return true;
    }
    return false;
}

std::string_view TRequest::Method() const {
    return Method_;
}

const TUri& TRequest::Uri() const {
    return Uri_;
}

bool TRequest::HasBody() const {
    return HasBody_;
}

bool TRequest::BodyConsumed() const {
    return BodyConsumed_;
}

TFuture<std::string> TRequest::ReadBodyFull() {
    std::string body;
    if (!Chunked_) {
        body.reserve(ContentLength_);
        while (ContentLength_ > 0) {
            char buffer[4096];
            ssize_t bytesRead = co_await ReadBodySomeContentLength(buffer, std::min(sizeof(buffer), ContentLength_));
            if (bytesRead <= 0) {
                throw std::runtime_error("Error reading request body");
            }
            body.append(buffer, bytesRead);
        }
    } else {
        while (!BodyConsumed_) {
            char buffer[4096];
            ssize_t bytesRead = co_await ReadBodySomeChunked(buffer, sizeof(buffer));
            if (bytesRead < 0) {
                throw std::runtime_error("Error reading request body");
            }
            if (bytesRead == 0) {
                break;
            }
            body.append(buffer, bytesRead);
        }
    }
    co_return body;
}

TFuture<ssize_t> TRequest::ReadBodySome(char* buffer, size_t size) {
    if (BodyConsumed_) {
        co_return 0;
    }
    if (size == 0) {
        // A 0-byte read cannot be told from a closed connection
        co_return 0;
    }
    if (!Chunked_) {
        co_return co_await ReadBodySomeContentLength(buffer, size);
    } else {
        co_return co_await ReadBodySomeChunked(buffer, size);
    }
}

TFuture<ssize_t> TRequest::ReadBodySomeContentLength(char* buffer, size_t size) {
    // read up to Content-Length
    if (ContentLength_ == 0) {
        BodyConsumed_ = true;
        co_return 0;
    }
    ssize_t bytesRead = co_await BodyReader_(buffer, std::min(size, ContentLength_));
    if (bytesRead == 0) {
        throw std::runtime_error("Connection closed before the end of the request body");
    }
    if (bytesRead > 0) {
        ContentLength_ -= bytesRead;
    }
    if (ContentLength_ == 0) {
        BodyConsumed_ = true;
    }
    co_return bytesRead;
}

TFuture<ssize_t> TRequest::ReadBodySomeChunked(char* buffer, size_t size) {
    // Read size\r\n
    // Read data\r\n

    auto readCrLf = [&]() -> TFuture<void> {
        char crlf[2];
        size_t got = 0;
        // ReadSome may deliver the two bytes separately
        while (got < 2) {
            auto size = co_await BodyReader_(crlf + got, 2 - got);
            if (size == 0) {
                throw std::runtime_error("Connection closed before the end of the request body");
            }
            if (size > 0) {
                got += size;
            }
        }
        if (crlf[0] != '\r' || crlf[1] != '\n') {
            throw std::runtime_error("Invalid chunked encoding");
        }
        co_return;
    };

    if (CurrentChunkSize_ == 0) {
        auto line = co_await ChunkHeaderReader_();
        // The line includes its CRLF
        if (!line.ends_with("\r\n")) {
            throw std::runtime_error("Invalid chunked encoding");
        }
        line.resize(line.size() - 2);
        CurrentChunkSize_ = ParseSize(std::string_view(line).substr(0, line.find(';')), 16, "chunk size");
        if (CurrentChunkSize_ == 0) {
            BodyConsumed_ = true;
            co_await readCrLf();
            co_return 0;
        }
    }

    size_t toRead = std::min(size, CurrentChunkSize_);
    ssize_t bytesRead = co_await BodyReader_(buffer, toRead);
    if (bytesRead == 0) {
        throw std::runtime_error("Connection closed before the end of the request body");
    }
    if (bytesRead > 0) {
        CurrentChunkSize_ -= bytesRead;
        if (CurrentChunkSize_ == 0) {
            co_await readCrLf();
        }
    }
    co_return bytesRead;
}

void TResponse::SetStatus(int statusCode) {
    StatusCode_ = statusCode;
}

void TResponse::SetHeader(const std::string& name, const std::string& value) {
    Headers_[name] = value;
}

TFuture<void> TResponse::CompleteWrite(const char* data, size_t size) {
    const char* p = data;
    size_t remaining = size;
    while (remaining != 0) {
        ssize_t written = co_await Writer_(p, remaining);
        if (written <= 0) {
            throw std::runtime_error("Error writing response body");
        }
        p += written;
        remaining -= written;
    }
    co_return;
}

TFuture<void> TResponse::SendHeaders() {
    // send response line and headers
    if (HeadersSent_) {
        co_return;
    }

    auto it = kHttpReasons.find(StatusCode_);
    std::string_view reason = it != kHttpReasons.end() ? it->second : "Unknown";
    std::string headerStr = "HTTP/1.1 " + std::to_string(StatusCode_) + " " + std::string(reason) + "\r\n";
    AppendFields(headerStr, Headers_);
    headerStr += "\r\n";
    HeadersSent_ = true;

    co_await CompleteWrite(headerStr.data(), headerStr.size());

    auto maybeChunked = Headers_.find("Transfer-Encoding");
    if (maybeChunked != Headers_.end()) {
        if (maybeChunked->second == "chunked") {
            Chunked_ = true;
        }
    }
    auto maybeIsClosed = Headers_.find("Connection");
    if (maybeIsClosed != Headers_.end()) {
        if (maybeIsClosed->second == "close") {
            IsClosed_ = true;
        }
    }
    co_return;
}

bool TResponse::IsClosed() const {
    return IsClosed_;
}

bool TResponse::IsComplete() const {
    return !Chunked_ || LastChunkSent_;
}

TFuture<void> TResponse::WriteBodyChunk(const char* data, size_t size) {
    // if chunked => send chunk size + \r\n + data + \r\n
    // else => send part of body
    if (Chunked_) {
        if (LastChunkSent_) {
            throw std::logic_error("WriteBodyChunk: the chunked body has ended");
        }
        // A zero-length chunk would be the last one.
        if (size == 0) {
            co_return;
        }
        char chunkHeader[24];
        int n = std::snprintf(chunkHeader, sizeof(chunkHeader), "%zx\r\n", size);
        co_await CompleteWrite(chunkHeader, n);
        co_await CompleteWrite(data, size);
        co_await CompleteWrite("\r\n", 2);
    } else {
        co_await CompleteWrite(data, size);
    }
}

TFuture<void> TResponse::WriteLastChunk(const TResponseHeaders& trailers) {
    if (!Chunked_) {
        throw std::logic_error("WriteLastChunk: no chunked body was started by SendHeaders()");
    }
    if (LastChunkSent_) {
        throw std::logic_error("WriteLastChunk: the chunked body has ended");
    }
    std::string lastChunk = "0\r\n";
    AppendFields(lastChunk, trailers);
    lastChunk += "\r\n";
    co_await CompleteWrite(lastChunk.data(), lastChunk.size());
    LastChunkSent_ = true;
}

TFuture<void> TResponse::WriteBodyFull(const std::string& data) {
    if (!HeadersSent_) {
        if (Headers_.find("Content-Length") == Headers_.end() && Headers_.find("Transfer-Encoding") == Headers_.end()) {
            Headers_["Content-Length"] = std::to_string(data.size());
        }
        co_await SendHeaders();
    }
    if (Chunked_) {
        // If chunked, we need to send the data in chunks
        size_t offset = 0;
        constexpr size_t chunkSize = 8192;
        while (offset < data.size()) {
            size_t toSend = std::min(data.size() - offset, chunkSize);
            co_await WriteBodyChunk(data.data() + offset, toSend);
            offset += toSend;
        }
        co_await WriteLastChunk();
    } else {
        // If not chunked, we can send the data all at once
        co_await CompleteWrite(data.data(), data.size());
    }
}

} // namespace NNet
