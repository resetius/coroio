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
    {429, "Too Many Requests"}, {431, "Request Header Fields Too Large"},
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

// A body the caller did not frame gets Content-Length; an empty one only where content
// is expected, so it is not mistaken for a missing body (RFC 9110, section 8.6).
bool AddsContentLength(const TResponseHeaders& fields, size_t bodySize, bool contentExpected) {
    return (bodySize > 0 || contentExpected)
        && !fields.contains("Content-Length") && !fields.contains("Transfer-Encoding");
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

// Header or trailer field lines, each ending with CRLF, up to an empty line; for duplicates
// the last value wins. THeaders views `lines`, TResponseHeaders copies them.
template<typename TFields>
void ParseFields(std::string_view lines, TFields& fields) {
    size_t pos = 0;
    while (pos < lines.size()) {
        size_t lineEnd = lines.find("\r\n", pos);
        if (lineEnd == std::string_view::npos || lineEnd == pos) {
            break;
        }
        std::string_view line = lines.substr(pos, lineEnd - pos);
        size_t colonPos = line.find(':');
        if (colonPos != std::string_view::npos) {
            std::string_view name = line.substr(0, colonPos);
            std::string_view value = line.substr(colonPos + 1);
            // Trim leading and trailing SP/HTAB (OWS) from value
            while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
                value.remove_prefix(1);
            }
            while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
                value.remove_suffix(1);
            }
            fields.insert_or_assign(typename TFields::key_type(name), typename TFields::mapped_type(value));
        }
        pos = lineEnd + 2;
    }
}

// THeaders or TResponseHeaders
template<typename TFields>
bool FieldIs(const TFields& fields, std::string_view name, std::string_view value) {
    auto it = fields.find(name);
    // Values compare like field names, without case
    THeaderNameLess less;
    return it != fields.end() && !less(it->second, value) && !less(value, it->second);
}

// The readers of a TRequest in the form NDetail::TBodyReader takes.
struct TRequestSource {
    std::function<TFuture<ssize_t>(char*, size_t)>& BodyReader;
    std::function<TFuture<std::string>()>& LineReader;

    TFuture<ssize_t> ReadSome(char* buffer, size_t size) {
        return BodyReader(buffer, size);
    }

    TFuture<std::string> ReadLine() {
        return LineReader();
    }
};

} // namespace

namespace NDetail {

template<typename TFields>
void TBodyReader::Start(const TFields& headers, bool untilClose) {
    Mode_ = untilClose ? EMode::UntilClose : EMode::Length;
    Left_ = 0;
    TrailerSize_ = 0;
    Trailers_.clear();
    auto contentLength = headers.find("Content-Length");
    if (contentLength != headers.end()) {
        Mode_ = EMode::Length;
        Left_ = ParseSize(contentLength->second, 10, "Content-Length");
    }
    if (FieldIs(headers, "Transfer-Encoding", "chunked")) {
        Mode_ = EMode::Chunked;
        Left_ = 0;
    }
    Consumed_ = Mode_ == EMode::Length && Left_ == 0;
}

template void TBodyReader::Start(const THeaders&, bool);
template void TBodyReader::Start(const TResponseHeaders&, bool);

void TBodyReader::StartChunk(std::string_view line) {
    // The line includes its CRLF
    if (!line.ends_with("\r\n")) {
        throw std::runtime_error("Invalid chunked encoding");
    }
    line.remove_suffix(2);
    Left_ = ParseSize(line.substr(0, line.find(';')), 16, "chunk size");
}

bool TBodyReader::AddTrailer(std::string_view line) {
    if (!line.ends_with("\r\n")) {
        throw std::runtime_error("Invalid chunked encoding");
    }
    if (line.size() == 2) {
        Consumed_ = true;
        return false;
    }
    TrailerSize_ += line.size();
    if (TrailerSize_ > MaxHeaderBlockSize) {
        throw std::runtime_error("Trailers exceed " + std::to_string(MaxHeaderBlockSize) + " bytes");
    }
    ParseFields(line, Trailers_);
    return true;
}

void TBodyReader::ThrowCut() {
    throw std::runtime_error("Connection closed before the end of the body");
}

std::string_view THttpClientBase::StartRequest(const TRequest& request) {
    // Its body is still on the connection it came from, so only its head would go out
    if (request.BodyReader_) {
        throw std::logic_error("THttpClient: a received request cannot be sent");
    }
    if (!IsReusable()) {
        throw std::logic_error("THttpClient: the connection cannot take a request");
    }
    HeadRequest_ = request.Method() == "HEAD";
    KeepAlive_ = !request.RequireConnectionClose();
    Ready_ = false;
    Exchange_.reset();
    Request_ = request.Header_;
    return Request_;
}

std::optional<TResponse> THttpClientBase::TakeHead(std::string_view head) {
    TResponse response(head, HeadRequest_);
    // 101 is final: it switches the connection to another protocol
    if (response.StatusCode() < 200 && response.StatusCode() != 101) {
        return std::nullopt;
    }
    KeepAlive_ = KeepAlive_ && !response.IsClosed();
    BodyDone_ = response.BodyConsumed();
    // Sent, so its memory goes; after an abandoned write it stays with the client
    std::string().swap(Request_);
    Exchange_ = std::make_shared<THttpClientBase*>(this);
    response.Client_ = Exchange_;
    Ready_ = true;
    return response;
}

void THttpClientBase::StartBodyRead() {
    if (!Ready_) {
        throw std::logic_error("THttpClient: the connection is busy, or failed");
    }
    Ready_ = false;
}

void THttpClientBase::FinishBodyRead(const TBodyReader& body) {
    BodyDone_ = body.Consumed();
    Ready_ = true;
}

} // namespace NDetail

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

TRequest::TRequest(std::string_view method, std::string_view target,
    const TResponseHeaders& headers, std::string_view body)
{
    // RFC 9112, section 3: the method is a token, SP and control characters would split the request line
    if (method.empty() || !std::all_of(method.begin(), method.end(), IsTokenChar)) {
        throw std::invalid_argument("invalid HTTP method: '" + std::string(method) + "'");
    }
    if (target.empty() || std::any_of(target.begin(), target.end(), [](char c) {
        return static_cast<unsigned char>(c) <= ' ' || c == '\x7f';
    })) {
        throw std::invalid_argument("invalid HTTP request target: '" + std::string(target) + "'");
    }
    Header_ = std::string(method) + " " + std::string(target) + " HTTP/1.1\r\n";
    AppendFields(Header_, headers);
    if (AddsContentLength(headers, body.size(), method == "POST" || method == "PUT" || method == "PATCH")) {
        Header_ += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    Header_ += "\r\n";
    // One write sends both; the fields end at the empty line
    Header_.append(body);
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
    ParseFields(std::string_view(Header_).substr(HeaderStartPos_), Headers_);
    Body_.Start(Headers_, false);
    HasBody_ = !Body_.Consumed();
}

const THeaders& TRequest::Headers() const {
    return Headers_;
}

const TResponseHeaders& TRequest::Trailers() const {
    return Body_.Trailers();
}

TFuture<void> TRequest::WaitHangUp() {
    if (!HangUpWaiter_) {
        throw std::system_error(std::make_error_code(std::errc::operation_not_supported),
            "the request has no hang-up waiter");
    }
    co_await HangUpWaiter_();
}

bool TRequest::RequireConnectionClose() const {
    return FieldIs(Headers_, "Connection", "close") || Version_ == "HTTP/1.0";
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
    return Body_.Consumed();
}

TFuture<std::string> TRequest::ReadBodyFull() {
    std::string body;
    body.reserve(Body_.ContentLengthLeft());
    while (true) {
        char buffer[4096];
        ssize_t bytesRead = co_await ReadBodySome(buffer, sizeof(buffer));
        if (bytesRead < 0) {
            throw std::runtime_error("Error reading request body");
        }
        if (bytesRead == 0) {
            co_return body;
        }
        body.append(buffer, bytesRead);
    }
}

TFuture<ssize_t> TRequest::ReadBodySome(char* buffer, size_t size) {
    if (!BodyReader_) {
        throw std::logic_error("TRequest: a request built to send has no body to read");
    }
    TRequestSource source{BodyReader_, ChunkHeaderReader_};
    co_return co_await Body_.ReadSome(source, buffer, size);
}

TResponse::TResponse(std::string_view head, bool headRequest) {
    // RFC 9112, section 4: HTTP/1.x SP 3DIGIT [SP reason-phrase]
    std::string_view statusLine = head.substr(0, head.find("\r\n"));
    unsigned status = 0;
    bool valid = statusLine.size() >= 12 && statusLine.starts_with("HTTP/1.")
        && statusLine[7] >= '0' && statusLine[7] <= '9' && statusLine[8] == ' '
        && (statusLine.size() == 12 || statusLine[12] == ' ');
    if (valid) {
        auto [ptr, ec] = std::from_chars(statusLine.data() + 9, statusLine.data() + 12, status);
        valid = ec == std::errc() && ptr == statusLine.data() + 12 && status >= 100;
    }
    if (!valid) {
        throw std::runtime_error("Invalid HTTP status line: '" + std::string(statusLine) + "'");
    }
    StatusCode_ = status;
    ParseFields(head.substr(statusLine.size() + 2), Headers_);
    // RFC 9112, section 6.3: these responses have no body, whatever their headers say
    if (headRequest || status < 200 || status == 204 || status == 304) {
        Body_.Start(TResponseHeaders{}, false);
    } else {
        Body_.Start(Headers_, true);
    }
    IsClosed_ = statusLine[7] == '0' || status == 101 || FieldIs(Headers_, "Connection", "close")
        || Body_.UntilClose();
}

TFuture<ssize_t> TResponse::ReadBodySome(char* buffer, size_t size) {
    auto client = Client_.lock();
    if (!client) {
        throw std::logic_error("TResponse: no body to read: not received, or its client is gone or sent again");
    }
    co_return co_await (*client)->ReadBody(Body_, buffer, size);
}

void TResponse::SetStatus(int statusCode) {
    StatusCode_ = statusCode;
}

void TResponse::SetHeader(const std::string& name, const std::string& value) {
    Headers_[name] = value;
}

TFuture<void> TResponse::CompleteWrite(const char* data, size_t size) {
    if (!Writer_) {
        throw std::logic_error("TResponse: a received response cannot be written");
    }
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

    Chunked_ = FieldIs(Headers_, "Transfer-Encoding", "chunked");
    IsClosed_ = FieldIs(Headers_, "Connection", "close");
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
        // An empty response needs "Content-Length: 0" too, else its body lasts until close
        if (AddsContentLength(Headers_, data.size(), true)) {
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
