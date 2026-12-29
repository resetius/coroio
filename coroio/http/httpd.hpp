#pragma once

#include <coroio/socket.hpp>
#include <coroio/accept_errors.hpp>
#include <coroio/corochain.hpp>
#include <coroio/sockutils.hpp>

#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace NNet
{

/// ASCII case-insensitive "less" for header names (RFC 9110 section 5.1).
struct THeaderNameLess {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const {
        return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) {
            return Lower(x) < Lower(y);
        });
    }
private:
    static char Lower(char c) {
        return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c;
    }
};

/// Request headers: names compare case-insensitively; for duplicates the last value wins.
using THeaders = std::map<std::string_view, std::string_view, THeaderNameLess>;
/// Response headers: names compare case-insensitively; the first-seen spelling of a name is kept.
using TResponseHeaders = std::map<std::string, std::string, THeaderNameLess>;

/// The longest header or trailer block that is read: 1 MiB. A longer one is an error, never truncated.
inline constexpr size_t MaxHeaderBlockSize = 1 << 20;

namespace NDetail {

class THttpClientBase;

/**
 * @brief Reads a received body as its message frames it (RFC 9112, section 6).
 *
 * The body ends after Content-Length bytes, at the last chunk of a chunked body
 * and its trailers, or when the connection closes. A connection that closes
 * before the end of a Content-Length or chunked body is an error, never the end
 * of the body. Shared by `TRequest` and `TResponse`.
 *
 * `TSource` provides `TFuture<ssize_t> ReadSome(char*, size_t)`, which returns
 * 0 when the connection is closed and a negative retry hint, and
 * `TFuture<std::string> ReadLine()`, which returns a line with its CRLF.
 */
class TBodyReader {
public:
    /**
     * @brief Takes the framing from the headers of a message.
     *
     * Without Content-Length and chunked Transfer-Encoding the body is empty,
     * or with `untilClose` lasts until the connection closes.
     *
     * @throws std::runtime_error if Content-Length is not a number.
     */
    template<typename TFields>
    void Start(const TFields& headers, bool untilClose);
    /// Returns `true` once the whole body has been read; at once for an empty body.
    bool Consumed() const { return Consumed_; }
    /// Returns `true` if the body lasts until the connection closes.
    bool UntilClose() const { return Mode_ == EMode::UntilClose; }
    /// Bytes left of a Content-Length body; 0 for other bodies.
    size_t ContentLengthLeft() const { return Mode_ == EMode::Length ? Left_ : 0; }
    /// Trailers of a chunked body, once it has been read to its end.
    const TResponseHeaders& Trailers() const { return Trailers_; }

    /**
     * @brief Reads up to `size` bytes of the body into `buffer`.
     *
     * Returns bytes read, 0 at the end of the body, or a negative retry hint.
     * A zero-size read returns 0 without reading; the end of the body is a 0
     * from a non-zero read, or `Consumed()`.
     *
     * @throws std::runtime_error if the connection closes before the end of a
     *         Content-Length or chunked body, or the chunked encoding is invalid.
     */
    template<typename TSource>
    TFuture<ssize_t> ReadSome(TSource& source, char* buffer, size_t size) {
        // A 0-byte read cannot be told from a closed connection
        if (Consumed_ || size == 0) {
            co_return 0;
        }
        if (Mode_ == EMode::Chunked && Left_ == 0) {
            StartChunk(co_await source.ReadLine());
            if (Left_ == 0) {
                while (AddTrailer(co_await source.ReadLine())) { }
                co_return 0;
            }
        }
        ssize_t bytesRead = co_await source.ReadSome(buffer, Mode_ == EMode::UntilClose ? size : std::min(size, Left_));
        if (bytesRead == 0) {
            if (Mode_ != EMode::UntilClose) {
                ThrowCut();
            }
            Consumed_ = true;
        } else if (bytesRead > 0 && Mode_ != EMode::UntilClose) {
            Left_ -= bytesRead;
            if (Left_ == 0 && Mode_ == EMode::Chunked) {
                co_await ReadCrLf(source);
            } else if (Left_ == 0) {
                Consumed_ = true;
            }
        }
        co_return bytesRead;
    }

private:
    // Takes a chunk-size line; a zero size is the last chunk.
    void StartChunk(std::string_view line);
    // Takes a trailer line; returns false at the empty line that ends the trailers.
    bool AddTrailer(std::string_view line);
    [[noreturn]] static void ThrowCut();

    template<typename TSource>
    TFuture<void> ReadCrLf(TSource& source) {
        char crlf[2];
        size_t got = 0;
        // ReadSome may deliver the two bytes separately
        while (got < 2) {
            auto size = co_await source.ReadSome(crlf + got, 2 - got);
            if (size == 0) {
                ThrowCut();
            }
            if (size > 0) {
                got += size;
            }
        }
        if (crlf[0] != '\r' || crlf[1] != '\n') {
            throw std::runtime_error("Invalid chunked encoding");
        }
    }

    enum class EMode { Length, Chunked, UntilClose };
    EMode Mode_ = EMode::Length;
    // Of the Content-Length body or of the current chunk
    size_t Left_ = 0;
    bool Consumed_ = true;
    size_t TrailerSize_ = 0;
    TResponseHeaders Trailers_;
};

} // namespace NDetail

/**
 * @brief Parsed HTTP request URI: `/path?key=value&...#fragment`.
 *
 * Constructed from the raw URI string found in the request line. Provides
 * typed access to the path, query parameters, and fragment.
 */
// /path?arg1=value1&arg2=value2#fragment
class TUri {
public:
    TUri() = default;
    /// Parses `uriStr` into path, query parameters, and fragment.
    TUri(const std::string& uriStr);
    /// Returns the decoded path component (e.g. `"/api/v1/users"`).
    const std::string& Path() const;
    /// Returns query parameters as a key→value map (e.g. `{"page": "2"}`).
    const std::map<std::string, std::string>& QueryParameters() const;
    /// Returns the fragment (the part after `#`), or empty string if absent.
    const std::string& Fragment() const;

private:
    void Parse(const std::string& uriStr);
    std::string Path_;
    std::map<std::string, std::string> QueryParameters_;
    std::string Fragment_;
};

/**
 * @brief An HTTP/1.1 request: received by `TWebServer`, or built to be sent by `THttpClient`.
 *
 * `TWebServer` constructs it from the parsed request headers and a body-reader
 * callback. The body is read lazily — call `ReadBodyFull()` or `ReadBodySome()`
 * to consume it. Both `Content-Length` and chunked transfer encoding are supported.
 *
 * Header string views (`Method()`, `Version()`, values in `Headers()`) reference
 * the internal header buffer and are valid for the lifetime of this object, so
 * it can be neither copied nor moved. Reading the body of a request built to
 * send throws `std::logic_error`.
 *
 * `hangUpWaiter` completes when the client hangs up; `TWebServer` passes the
 * connection's `TSocket::Monitor()`.
 */
class TRequest {
public:
    TRequest(std::string&& header,
        std::function<TFuture<ssize_t>(char*, size_t)> bodyReader,
        std::function<TFuture<std::string>()> chunkHeaderReader = {},
        std::function<TFuture<void>()> hangUpWaiter = {});
    /**
     * @brief Builds a request for `THttpClient::Do()`; the accessors below read it as sent.
     *
     * Adds `Content-Length` for a non-empty `body`, and `Content-Length: 0` for
     * an empty one of POST, PUT and PATCH, unless `headers` has `Content-Length`
     * or `Transfer-Encoding`. HTTP/1.1 needs a `Host` header.
     *
     * @throws std::invalid_argument if the method is not a token, the target is
     *         empty or holds a control character or a space, or a header is
     *         invalid as in `TResponse::SendHeaders()`.
     * @throws std::runtime_error if Content-Length is not a number.
     */
    TRequest(std::string_view method, std::string_view target,
        const TResponseHeaders& headers = {}, std::string_view body = {});
    TRequest(const TRequest&) = delete;
    TRequest& operator=(const TRequest&) = delete;
    /// HTTP method string (e.g. `"GET"`, `"POST"`).
    std::string_view Method() const;
    /// Parsed request URI.
    const TUri& Uri() const;
    /// HTTP version string (e.g. `"HTTP/1.1"`).
    std::string_view Version() const { return Version_; }

    /// Returns `true` if the request has a body (non-zero Content-Length or chunked).
    bool HasBody() const;
    /**
     * @brief Reads and returns the entire request body as a string.
     *
     * Buffers all data up to `Content-Length` or until the final chunk.
     * @throws std::runtime_error if the connection closes before the body is complete.
     */
    TFuture<std::string> ReadBodyFull();
    /**
     * @brief Reads up to `size` bytes of the request body into `buffer`.
     *
     * Returns bytes read, `0` at end-of-body, or a negative retry hint.
     * A zero-size read returns `0` without reading; the end of the body is a `0`
     * from a non-zero read, or `BodyConsumed()`.
     * Respects `Content-Length` and chunked encoding transparently.
     *
     * @throws std::runtime_error if the connection closes before the body is complete.
     */
    TFuture<ssize_t> ReadBodySome(char* buffer, size_t size);
    /// Returns `true` once the full body has been read.
    bool BodyConsumed() const;
    /// Returns `true` if the client sent `Connection: close` or is HTTP/1.0.
    bool RequireConnectionClose() const;
    /// All request headers as a `name → value` map (views into the header buffer).
    const THeaders& Headers() const;
    /// Trailers of a chunked body, once it has been read to its end.
    const TResponseHeaders& Trailers() const;
    /**
     * @brief Completes when the client closes the connection or shuts down its writing side.
     *
     * Lets a handler stop work for a client that has gone, such as a long
     * computation of the answer. Reads of the body and writes of the response may
     * wait at the same time, and unread data does not complete it. Destroying the
     * future stops the wait; it must not outlive the request. At most one wait per
     * request: the poller keeps one hang-up waiter per socket, so a second one
     * replaces the first, which is then never resumed.
     *
     * @throws std::system_error with std::errc::operation_not_supported, when
     *         awaited, if the poller does not report remote hang-ups (see
     *         TSocket::Monitor()) or the request has no hang-up waiter.
     */
    TFuture<void> WaitHangUp();

private:
    friend class NDetail::THttpClientBase;

    void ParseRequestLine();
    void ParseHeaders();

    // The head as received; of a request to send, the head and the body
    std::string Header_;
    size_t HeaderStartPos_ = 0;
    THeaders Headers_;
    bool HasBody_ = false;
    NDetail::TBodyReader Body_;
    std::function<TFuture<ssize_t>(char*, size_t)> BodyReader_;
    std::function<TFuture<std::string>()> ChunkHeaderReader_;
    std::function<TFuture<void>()> HangUpWaiter_;
    std::string_view Method_;
    TUri Uri_;
    std::string_view Version_;
};

/**
 * @brief An HTTP/1.1 response: built and sent by a router handler, or received by `THttpClient::Do()`.
 *
 * Typical usage in a router handler:
 * @code
 * response.SetStatus(200);
 * response.SetHeader("Content-Type", "text/plain");
 * co_await response.WriteBodyFull("hello");    // sends headers with Content-Length, then the body
 * // -- or streaming --
 * response.SetHeader("Transfer-Encoding", "chunked");
 * co_await response.SendHeaders();
 * co_await response.WriteBodyChunk(data, size);
 * co_await response.WriteLastChunk();
 * @endcode
 *
 * `SetStatus` and `SetHeader` must be called **before** the headers are sent
 * (by `SendHeaders` or, implicitly, by `WriteBodyFull`).
 * After that, only body-write methods may be called.
 *
 * A received response has its `StatusCode()` and `Headers()`, and its body is
 * read with `ReadBodySome()` through the client that received it. Writing it
 * throws `std::logic_error`.
 */
class TResponse {
public:
    TResponse(std::function<TFuture<ssize_t>(const void*, size_t)> writer)
        : Writer_(std::move(writer))
    {}
    TResponse(const TResponse&) = delete;
    TResponse& operator=(const TResponse&) = delete;
    TResponse(TResponse&&) = default;
    TResponse& operator=(TResponse&&) = default;
    /// Sets the HTTP status code (default is 200). Must be called before `SendHeaders`.
    void SetStatus(int statusCode);
    /// Adds or replaces a response header. Must be called before `SendHeaders`.
    void SetHeader(const std::string& name, const std::string& value);
    /**
     * @brief Sends the status line and all accumulated headers to the client.
     *
     * Call it after `SetStatus`/`SetHeader` and before any body write, except
     * when `WriteBodyFull` is the only body write: it sends the headers itself.
     * A repeated call has no effect.
     *
     * @throws std::invalid_argument if a header name is not a token or a value
     *         holds CR, LF or NUL (RFC 9110, sections 5.1 and 5.5); nothing is sent.
     */
    TFuture<void> SendHeaders();
    /**
     * @brief Writes `data` as one chunk using Transfer-Encoding: chunked.
     *
     * Call `SendHeaders()` first (without a `Content-Length` header). Repeat for
     * each chunk, then end the body with `WriteLastChunk()`. A zero `size` writes
     * nothing, as a zero-length chunk would end the body.
     *
     * @throws std::logic_error after the last chunk of a chunked body.
     */
    TFuture<void> WriteBodyChunk(const char* data, size_t size);
    /**
     * @brief Ends a chunked body: writes the zero-length last chunk and `trailers`.
     *
     * Call it after `SendHeaders()` with `Transfer-Encoding: chunked`, and
     * announce the trailer names with a `Trailer` header. Nothing may be written
     * after it. On HTTP/1.1 without `Connection: close` the server then reads the
     * next request on the connection.
     *
     * @throws std::logic_error if no chunked body was started, or after the last chunk.
     * @throws std::invalid_argument if a trailer name is not a token or a value
     *         holds CR, LF or NUL (RFC 9110, sections 5.1 and 5.5).
     */
    TFuture<void> WriteLastChunk(const TResponseHeaders& trailers = {});
    /**
     * @brief Writes the full body, sending the headers first if they were not sent yet.
     *
     * If `SendHeaders()` has not been called, sets `Content-Length` to the body
     * size (unless `Content-Length` or `Transfer-Encoding` is already set) and
     * sends the headers. If it has, only the body is written. A chunked body
     * ends with the last chunk.
     */
    TFuture<void> WriteBodyFull(const std::string& data);
    /**
     * @brief Returns `true` if the connection ends after this response.
     *
     * A response to send ends it with `Connection: close`; a received one also
     * with HTTP/1.0, status 101, or a body that lasts until the connection closes.
     */
    bool IsClosed() const;
    /**
     * @brief Returns `false` while a chunked body has not been ended by its last chunk.
     *
     * The client of an incomplete response cannot find its end, so the server
     * closes the connection after the handler.
     */
    bool IsComplete() const;
    /// Returns the status code set via `SetStatus` (default 200), or received.
    int StatusCode() const {
        return StatusCode_;
    }
    /// The headers set via `SetHeader`, or received; for duplicates the last value wins.
    const TResponseHeaders& Headers() const { return Headers_; }
    /// Trailers of a received chunked body, once it has been read to its end.
    const TResponseHeaders& Trailers() const { return Body_.Trailers(); }
    /**
     * @brief Reads up to `size` bytes of a received body into `buffer`.
     *
     * Reads through the client that received the response, see `THttpClient`.
     * A zero-size read returns 0 without reading; the end of the body is a 0
     * from a non-zero read, or `BodyConsumed()`.
     *
     * @return Bytes read, or 0 at the end of the body.
     * @throws std::logic_error if the response was not received, its client is
     *         gone or has sent the next request, or an operation of the client is
     *         pending or failed.
     * @throws std::runtime_error if the connection closes before the end of a
     *         Content-Length or chunked body, or the chunked encoding is invalid.
     */
    TFuture<ssize_t> ReadBodySome(char* buffer, size_t size);
    /// Returns `true` once a received body has been read to its end; always for a response to send.
    bool BodyConsumed() const { return Body_.Consumed(); }

private:
    friend class NDetail::THttpClientBase;

    // A received response: parses the status line and the headers of `head`.
    TResponse(std::string_view head, bool headRequest);
    TFuture<void> CompleteWrite(const char* data, size_t size);

    int StatusCode_ = 200;
    TResponseHeaders Headers_;
    bool HeadersSent_ = false;
    bool Chunked_ = false;
    bool LastChunkSent_ = false;
    bool IsClosed_ = false;
    std::function<TFuture<ssize_t>(const void*, size_t)> Writer_;
    NDetail::TBodyReader Body_;
    // Of a received response; expires with the next request or the client
    std::weak_ptr<NDetail::THttpClientBase*> Client_;
};

/**
 * @brief Interface for HTTP request handlers.
 *
 * Implement `HandleRequest` to process requests and write responses. A single
 * router instance is shared across all connections; implementations must be
 * stateless or protect shared state explicitly (though a single-threaded event
 * loop means no concurrent calls in practice).
 *
 * @code
 * struct MyRouter : IRouter {
 *     TFuture<void> HandleRequest(TRequest& req, TResponse& res) override {
 *         res.SetStatus(200);
 *         res.SetHeader("Content-Type", "text/plain");
 *         co_await res.WriteBodyFull("hello");
 *     }
 * };
 * @endcode
 */
struct IRouter {
    virtual TFuture<void> HandleRequest(TRequest& request, TResponse& response) = 0;
    virtual ~IRouter() = default;
};

/**
 * @brief HTTP/1.1 server that accepts connections and dispatches to a router.
 *
 * Takes ownership of a bound, listening socket. Call `Start()` to launch the
 * accept loop as a detached `TVoidTask`.
 *
 * A request header block longer than `MaxHeaderBlockSize` is answered with 431 and
 * the connection is closed; the 431 is best effort, a peer that keeps sending may
 * see a reset instead. A longer chunk-size line, trailer line or trailer block
 * of a request body makes `ReadBodySome()` throw, so a handler that lets it pass
 * ends the connection.
 *
 * @tparam TSocket A bound+listening socket type (e.g. `TDefaultPoller::TSocket`).
 *
 * @code
 * using TSocket = TDefaultPoller::TSocket;
 * TSocket sock(loop.Poller(), addr.Domain());
 * sock.Bind(addr); sock.Listen();
 *
 * MyRouter router;
 * TWebServer<TSocket> server(std::move(sock), router);
 * server.Start();
 * loop.Loop();
 * @endcode
 */
template<typename TSocket>
class TWebServer {
public:
    /**
     * @brief Constructs the server.
     *
     * @param serverSocket Bound, listening socket (moved in; owned by the server).
     * @param router       Request handler; must outlive this server.
     * @param logger       Optional nginx-style access-log callback.
     */
    TWebServer(TSocket&& serverSocket, IRouter& router, std::function<void(const std::string&)> logger = {})
        : ServerSocket(std::move(serverSocket))
        , Router(router)
        , Logger(std::move(logger))
    {}

    /**
     * @brief Starts the accept loop as a detached `TVoidTask`.
     *
     * Runs forever, accepting connections and spawning a per-connection handler
     * coroutine for each. Returns immediately (the loop is detached).
     *
     * Accept errors are reported only to the logger, so without one they are
     * silent. After an error that is not transient the loop sleeps 100 ms and
     * accepts again.
     */
    TVoidTask Start() {
        while (true) {
            auto clientSocket = co_await ServerSocket.Accept();
            if (clientSocket) {
                HandleClient(std::move(*clientSocket));
            } else if (!IsTransientAcceptError(clientSocket.error())) {
                if (Logger) {
                    Logger("Accept failed: " + std::system_category().message(clientSocket.error()));
                }
                co_await ServerSocket.Poller()->Sleep(std::chrono::milliseconds(100));
            }
        }
    }

private:
    TVoidTask HandleClient(TSocket clientSocket) {
        auto byteReader = TByteReader<TSocket>(clientSocket);

        auto bodyReader = [&](char* buffer, size_t size) -> TFuture<ssize_t> {
            co_return co_await byteReader.ReadSome(buffer, size);
        };

        auto chunkHeaderReader = [&]() -> TFuture<std::string> {
            co_return co_await byteReader.ReadUntil("\r\n", MaxHeaderBlockSize);
        };

        auto bodyWriter = [&](const void* data, size_t size) -> TFuture<ssize_t> {
            co_return co_await clientSocket.WriteSome(data, size);
        };

        auto hangUpWaiter = [&]() -> TFuture<void> {
            co_await clientSocket.Monitor();
        };

        std::string clientString = clientSocket.RemoteAddr() ? clientSocket.RemoteAddr()->ToString() : "unknown";

        try {
            while (true) {
                // co_await is not allowed in a handler, so the failure is handled below
                std::optional<std::string> header;
                try {
                    header = co_await byteReader.ReadUntil("\r\n\r\n", MaxHeaderBlockSize);
                } catch (const TDelimiterNotFound&) {
                }
                if (!header) {
                    TResponse tooLarge(bodyWriter);
                    tooLarge.SetStatus(431);
                    tooLarge.SetHeader("Connection", "close");
                    co_await tooLarge.WriteBodyFull("");
                    break;
                }
                TRequest request(std::move(*header), bodyReader, chunkHeaderReader, hangUpWaiter);
                TResponse response(bodyWriter);
                co_await Router.HandleRequest(request, response);
                Log(request, response, clientString);
                if (response.IsClosed() || !response.IsComplete() || request.RequireConnectionClose()) {
                    break;
                }
            }
        } catch (const std::exception& ex) {
            if (Logger) {
                Logger(std::string("Client handler exception: ") + ex.what());
            }
        }
        co_return;
    }

    void Log(const TRequest& request, const TResponse& response, const std::string& clientString) {
        if (!Logger) {
            return;
        }
        LogStream.str("");
        LogStream.clear();

        // Build full path with query parameters if any
        std::string fullPath = request.Uri().Path();
        const auto& qp = request.Uri().QueryParameters();
        if (!qp.empty()) {
            fullPath.push_back('?');
            bool first = true;
            for (const auto& [k,v] : qp) {
                if (!first) fullPath.push_back('&');
                first = false;
                fullPath.append(k);
                fullPath.push_back('=');
                fullPath.append(v);
            }
        }

        // Timestamp in nginx style: [08/Nov/2025:15:23:10 +0100]
        auto now = std::chrono::system_clock::now();
        std::time_t raw = std::chrono::system_clock::to_time_t(now);
        std::tm localTm{};
        std::tm gmTm{};
#if defined(_WIN32)
        localtime_s(&localTm, &raw);
        gmtime_s(&gmTm, &raw);
#else
        localtime_r(&raw, &localTm);
        gmtime_r(&raw, &gmTm);
#endif
        // Compute timezone offset
        // mktime converts tm in local time to time_t; difference gives offset vs UTC
        std::time_t localTime = std::mktime(&localTm);
        std::time_t gmTime = std::mktime(&gmTm);
        long tzOffsetSec = static_cast<long>(difftime(localTime, gmTime));
        int tzSign = tzOffsetSec >= 0 ? 1 : -1;
        tzOffsetSec = std::labs(tzOffsetSec);
        int tzHours = static_cast<int>(tzOffsetSec / 3600);
        int tzMins = static_cast<int>((tzOffsetSec % 3600) / 60);
        char tzBuf[8];
        std::snprintf(tzBuf, sizeof(tzBuf), "%c%02d%02d", tzSign > 0 ? '+' : '-', tzHours, tzMins);

        // Prepare HTTP version string
        std::string_view ver = request.Version();
        bool hasHttpPrefix = ver.size() >= 5 && ver.substr(0,5) == "HTTP/";

        LogStream << clientString << " - - [" << std::put_time(&localTm, "%d/%b/%Y:%H:%M:%S ") << tzBuf << "] \""
                  << request.Method() << ' ' << fullPath << ' ' << (hasHttpPrefix ? std::string(ver) : (std::string("HTTP/") + std::string(ver))) << "\" "
                  << response.StatusCode() << ' ' << '-' << ' ' << "\"-\" \"-\"";
        Logger(LogStream.str());
    }

    TSocket ServerSocket;
    IRouter& Router;
    std::function<void(const std::string&)> Logger;
    std::ostringstream LogStream;
};

namespace NDetail {

/// The part of `THttpClient` that does not depend on the socket type.
class THttpClientBase {
public:
    virtual ~THttpClientBase() = default;

    /**
     * @brief Returns `true` if `Do()` may send another request on the connection.
     *
     * It may not while an operation is pending, until the body of the last
     * response has been read to its end, after a response that ends the
     * connection (`Connection: close` from either side, HTTP/1.0, or a body
     * that lasts until the connection closes), and for good after an operation
     * failed or its future was destroyed before it completed.
     */
    bool IsReusable() const { return Ready_ && KeepAlive_ && BodyDone_; }

protected:
    // Checks the state and copies the bytes to send; the connection is busy until the head arrives.
    std::string_view StartRequest(const TRequest& request);
    // Takes a response head; returns nothing for an interim (1xx) response, which is skipped.
    std::optional<TResponse> TakeHead(std::string_view head);
    // Checks the state; the connection is busy until FinishBodyRead().
    void StartBodyRead();
    void FinishBodyRead(const TBodyReader& body);

private:
    friend class NNet::TResponse;

    // Reads the body of the last response
    virtual TFuture<ssize_t> ReadBody(TBodyReader& body, char* buffer, size_t size) = 0;

    // False while an operation is pending, and for good after one failed or was abandoned
    bool Ready_ = true;
    bool KeepAlive_ = true;
    // The body of the last response has been read to its end
    bool BodyDone_ = true;
    bool HeadRequest_ = false;
    // The last response holds it weakly, so its reads fail once the client is gone or sends again
    std::shared_ptr<THttpClientBase*> Exchange_;
    // The head and body being sent, so the request may die once Do() returns
    std::string Request_;
};

} // namespace NDetail

/**
 * @brief HTTP/1.1 client over one connected socket.
 *
 * `Do()` sends a `TRequest` and completes with the `TResponse` once its status
 * line and headers have been read; `TResponse::ReadBodySome()` then reads the
 * body as it arrives, so a body may be endless. The body is framed by the code
 * that reads the body of a `TRequest`: by Content-Length, chunked with trailers,
 * or until the connection closes. A connection that closes before the end of a
 * Content-Length or chunked body is an error, never the end of the body.
 *
 * The caller connects the socket and passes it in, owned by the client from
 * then on. Any socket type with `ReadSome` and `WriteSome` works, e.g.
 * `TPoller::TSocket` or `TSslSocket<TSocket>`.
 *
 * One operation at a time, on the thread of the socket's poller. A pending
 * `Do()` or `ReadBodySome()` may be destroyed at any suspension point, as
 * `Any()` does to the futures that lose: the connection is then unusable, and
 * later calls throw `std::logic_error`. So a timeout is `Any()` of the call and
 * a `Sleep()`.
 *
 * Lifetime: `Do()` copies its request before it suspends, so the request may be
 * destroyed once `Do()` returns its future. A response reads its body through
 * the client, until the next `Do()` and while the client lives; after that its
 * reads throw `std::logic_error`. Destroy pending futures before the client and
 * the response.
 *
 * Header and trailer blocks longer than `MaxHeaderBlockSize` are an error.
 * Interim (1xx) responses are skipped. The body of a response must be read to
 * its end before the next request on the connection, see `IsReusable()`.
 *
 * @tparam TSocket A connected socket type.
 *
 * @code
 * TSocket socket(poller, address.Domain());
 * co_await socket.Connect(address);
 * THttpClient<TSocket> client(std::move(socket));
 * TResponse response = co_await client.Do(TRequest("GET", "/", {{"Host", "localhost"}}));
 * char buffer[4096];
 * while (ssize_t size = co_await response.ReadBodySome(buffer, sizeof(buffer))) {
 *     std::cout << std::string_view(buffer, size);
 * }
 * @endcode
 */
template<typename TSocket>
class THttpClient final: public NDetail::THttpClientBase {
public:
    /// Takes a connected socket.
    explicit THttpClient(TSocket&& socket)
        : Socket_(std::move(socket))
        , Reader_(Socket_)
        , Source_{Reader_}
    { }

    THttpClient(const THttpClient&) = delete;
    THttpClient& operator=(const THttpClient&) = delete;

    /**
     * @brief Sends a request and reads the status line and headers of its response.
     *
     * Copies the request first: it may be destroyed as soon as `Do()` returns its future.
     *
     * @throws std::logic_error if `IsReusable()` is false.
     * @throws std::logic_error if `request` was received by a server rather than built to send.
     * @throws std::runtime_error if the response head is invalid or longer than
     *         `MaxHeaderBlockSize`, or the connection closes before it ends.
     */
    TFuture<TResponse> Do(const TRequest& request) {
        std::string_view message = StartRequest(request);
        co_await TByteWriter<TSocket>(Socket_).Write(message.data(), message.size());
        while (true) {
            if (auto response = TakeHead(co_await Reader_.ReadUntil("\r\n\r\n", MaxHeaderBlockSize))) {
                co_return std::move(*response);
            }
        }
    }

private:
    // Bytes that were not read ahead with the head or a chunk-size line come straight from the socket
    TFuture<ssize_t> ReadBody(NDetail::TBodyReader& body, char* buffer, size_t size) override {
        StartBodyRead();
        ssize_t bytesRead;
        // A negative count is a retry hint of the socket
        while ((bytesRead = co_await body.ReadSome(Source_, buffer, size)) < 0) { }
        FinishBodyRead(body);
        co_return bytesRead;
    }

    // The reads of TBodyReader over the buffered reader of the connection
    struct TSource {
        TByteReader<TSocket>& Reader;

        TFuture<ssize_t> ReadSome(char* buffer, size_t size) {
            return Reader.ReadSome(buffer, size);
        }

        TFuture<std::string> ReadLine() {
            co_return co_await Reader.ReadUntil("\r\n", MaxHeaderBlockSize);
        }
    };

    TSocket Socket_;
    TByteReader<TSocket> Reader_;
    TSource Source_;
};

} // namespace NNet {
