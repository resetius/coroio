#include <chrono>
#include <deque>
#include <array>
#include <exception>
#include <sstream>
#include <stddef.h>
#include <signal.h>
#include <iostream>
#include <unordered_set>

#if defined(__SANITIZE_ADDRESS__) && defined(__linux__)
#include <sanitizer/lsan_interface.h>
#endif

#include <coroio/all.hpp>
#include <coroio/http/httpd.hpp>

#include "testlib.h"
#include "perf.h"

using namespace NNet;

void test_http_uri_parsing() {
    {
        NNet::TUri uri("/path/to/resource?param1=value1&param2=value2#fragment");
        ASSERT_STREQ(uri.Path().c_str(), "/path/to/resource");
        auto params = uri.QueryParameters();
        ASSERT_TRUE(params.size() == 2);
        ASSERT_STREQ(params["param1"].c_str(), "value1");
        ASSERT_STREQ(params["param2"].c_str(), "value2");
        ASSERT_STREQ(uri.Fragment().c_str(), "fragment");
    }
    {
        NNet::TUri uri("/simple/path");
        ASSERT_STREQ(uri.Path().c_str(), "/simple/path");
        auto params = uri.QueryParameters();
        ASSERT_TRUE(params.empty());
        ASSERT_STREQ(uri.Fragment().c_str(), "");
    }
    {
        NNet::TUri uri("/path/with/fragment#onlyfragment");
        ASSERT_STREQ(uri.Path().c_str(), "/path/with/fragment");
        auto params = uri.QueryParameters();
        ASSERT_TRUE(params.empty());
        ASSERT_STREQ(uri.Fragment().c_str(), "onlyfragment");
    }
    // encoded variants
    {
        NNet::TUri uri("/path%20with%20spaces?param%201=value%201#frag%20ment");
        ASSERT_STREQ(uri.Path().c_str(), "/path with spaces");
        auto params = uri.QueryParameters();
        ASSERT_TRUE(params.size() == 1);
        ASSERT_STREQ(params["param 1"].c_str(), "value 1");
        ASSERT_STREQ(uri.Fragment().c_str(), "frag ment");
    }
}

void test_http_request_handling_basic() {
    // Basic request parsing test
    std::string rawRequest =
        "GET /test/path?arg=value#frag HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "User-Agent: TestClient/1.0\r\n"
        "Content-Length: 11\r\n"
        "\r\n"
        "Hello World";

    std::vector<char> requestData(rawRequest.begin(), rawRequest.end());
    size_t headerEndPos = rawRequest.find("\r\n\r\n") + 4;
    std::string headerPart(rawRequest.begin(), rawRequest.begin() + headerEndPos);

    auto bodyReader = [requestData, headerEndPos](char* buffer, size_t size) -> TFuture<ssize_t> {
        size_t bodyStart = headerEndPos;
        size_t bodySize = requestData.size() - bodyStart;
        size_t toRead = std::min(size, bodySize);
        std::memcpy(buffer, requestData.data() + bodyStart, toRead);
        co_return toRead;
    };

    TRequest request(std::move(headerPart), bodyReader);

    ASSERT_TRUE(request.Method() == "GET");
    ASSERT_STREQ(request.Uri().Path().c_str(), "/test/path");
    auto params = request.Uri().QueryParameters();
    ASSERT_TRUE(params.size() == 1);
    ASSERT_STREQ(params["arg"].c_str(), "value");

    std::string body;
    [](TRequest& request, std::string& body) -> TVoidTask {
        body = co_await request.ReadBodyFull();
    } (request, body);
    ASSERT_STREQ(body.c_str(), "Hello World");
}

void test_http_request_handling_advanced() {
    // part of body in raw data, rest via body reader
    std::string rawRequestPart =
        "POST /submit/data HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Content-Length: 23\r\n"
        "\r\n"
        "PartialBody"
        "MoreBodyData";

    std::vector<char> requestData(rawRequestPart.begin(), rawRequestPart.end());
    size_t headerEndPos = rawRequestPart.find("\r\n\r\n") + 4;
    std::string headerPart(rawRequestPart.begin(), rawRequestPart.begin() + headerEndPos);

    auto bodyReader = [rawRequestPart, headerEndPos](char* buffer, size_t size) -> TFuture<ssize_t> {
        size_t bodyStart = headerEndPos;
        size_t bodySize = rawRequestPart.size() - bodyStart;
        size_t toRead = std::min(size, bodySize);
        std::memcpy(buffer, rawRequestPart.data() + bodyStart, toRead);
        co_return toRead;
    };

    TRequest request(std::move(headerPart), bodyReader);

    ASSERT_TRUE(request.Method() == "POST");
    ASSERT_STREQ(request.Uri().Path().c_str(), "/submit/data");
    auto params = request.Uri().QueryParameters();
    ASSERT_TRUE(params.empty());

    std::string body;
    [](TRequest& request, std::string& body) -> TVoidTask {
        try {
            body = co_await request.ReadBodyFull();
        } catch (const std::exception& e) {
            std::cerr << "Error reading body: " << e.what() << "\n";
        }
    } (request, body);
    ASSERT_STREQ(body.c_str(), "PartialBodyMoreBodyData");
}

void test_http_request_handling_2requests_in_1buffer() {
    // Two requests in one buffer
    std::string rawRequests =
        "GET /first HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Content-Length: 5\r\n"
        "\r\n"
        "Hello"
        "POST /second HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Content-Length: 5\r\n"
        "\r\n"
        "Hello";

    std::vector<char> requestData(rawRequests.begin(), rawRequests.end());
    // Check parse of first request
    size_t firstHeaderEndPos = rawRequests.find("\r\n\r\n") + 4;
    std::string firstHeaderPart(rawRequests.begin(), rawRequests.begin() + firstHeaderEndPos);

    auto firstBodyReader = [requestData, firstHeaderEndPos](char* buffer, size_t size) -> TFuture<ssize_t> {
        size_t bodyStart = firstHeaderEndPos;
        size_t bodySize = 5; // known from Content-Length
        size_t toRead = std::min(size, bodySize);
        std::memcpy(buffer, requestData.data() + bodyStart, toRead);
        co_return toRead;
    };
    TRequest firstRequest(std::move(firstHeaderPart), firstBodyReader);
    ASSERT_TRUE(firstRequest.Method() == "GET");
    ASSERT_STREQ(firstRequest.Uri().Path().c_str(), "/first");
    std::string firstBody;
    [](TRequest& request, std::string& body) -> TVoidTask {
        body = co_await request.ReadBodyFull();
    } (firstRequest, firstBody);
    ASSERT_STREQ(firstBody.c_str(), "Hello");
}

void test_http_request_handling_chunked_body() {
    // Chunked transfer encoding request
    std::string rawRequest =
        "POST /chunked HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n"
        "5\r\n"
        "Hello\r\n"
        "6\r\n"
        " World\r\n"
        "0\r\n"
        "\r\n";

    std::vector<char> requestData(rawRequest.begin(), rawRequest.end());
    size_t headerEndPos = rawRequest.find("\r\n\r\n") + 4;
    std::string headerPart(rawRequest.begin(), rawRequest.begin() + headerEndPos);
    size_t bodyStartPos = headerEndPos;
    std::string bodyPart(rawRequest.begin() + bodyStartPos, rawRequest.end());

    auto bodyPos = 0;

    auto bodyReader = [&bodyPart, &bodyPos](char* buffer, size_t size) -> TFuture<ssize_t> {
        size_t bodySize = bodyPart.size() - bodyPos;
        size_t toRead = std::min(size, bodySize);
        std::memcpy(buffer, bodyPart.data() + bodyPos, toRead);
        bodyPos += toRead;
        co_return toRead;
    };

    auto chunkHeaderReader = [&bodyPart, &bodyPos]() -> TFuture<std::string> {
        // read until \r\n from bodyPart
        std::string result;
        auto oldPos = bodyPos;
        bodyPos = bodyPart.find("\r\n", oldPos);
        if (bodyPos != std::string::npos) {
            result = bodyPart.substr(oldPos, bodyPos - oldPos + 2);
        }
        bodyPos += 2;
        co_return result;
    };

    TRequest request(std::move(headerPart), bodyReader, chunkHeaderReader);
    ASSERT_TRUE(request.Method() == "POST");
    ASSERT_STREQ(request.Uri().Path().c_str(), "/chunked");

    std::string body;
    [](TRequest& request, std::string& body) -> TVoidTask {
        try {
            body = co_await request.ReadBodyFull();
        } catch (const std::exception& e) {
            std::cerr << "Error reading request body: " << e.what() << std::endl;
        }
    } (request, body);
    ASSERT_STREQ(body.c_str(), "Hello World");
}

void test_http_response_handling_basic() {
    std::string responseData;
    auto writer = [&](const void* data, size_t size) -> TFuture<ssize_t> {
        std::string str(static_cast<const char*>(data), size);
        responseData += str;
        co_return size;
    };

    TResponse response(writer);
    response.SetStatus(200);
    response.SetHeader("Content-Type", "text/plain");
    response.SetHeader("Connection", "close");

    [](TResponse& response) -> TVoidTask {
        co_await response.SendHeaders();
        co_await response.WriteBodyFull("Hello, World!");
    } (response);

    std::string expectedResponse =
        "HTTP/1.1 200 OK\r\n"
        "Connection: close\r\n"
        "Content-Type: text/plain\r\n"
        "\r\n"
        "Hello, World!";
    ASSERT_STREQ(responseData.c_str(), expectedResponse.c_str());
}

void test_http_response_handling_chunked() {
    std::string responseData;
    auto writer = [&](const void* data, size_t size) -> TFuture<ssize_t> {
        std::string str(static_cast<const char*>(data), size);
        responseData += str;
        co_return size;
    };

    TResponse response(writer);
    response.SetStatus(200);
    response.SetHeader("Content-Type", "text/plain");
    response.SetHeader("Transfer-Encoding", "chunked");

    [](TResponse& response) -> TVoidTask {
        co_await response.SendHeaders();
        co_await response.WriteBodyChunk("Hello, ", 7);
        // An empty chunk writes nothing: it does not end the body
        co_await response.WriteBodyChunk("", 0);
        co_await response.WriteBodyChunk("World!", 6);
        co_await response.WriteLastChunk();
    } (response);

    std::string expectedResponse =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/plain\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n"
        "7\r\n"
        "Hello, \r\n"
        "6\r\n"
        "World!\r\n"
        "0\r\n"
        "\r\n";
    ASSERT_STREQ(responseData.c_str(), expectedResponse.c_str());
}

void test_http_response_handling_last_chunk_with_trailers() {
    std::string responseData;
    auto writer = [&](const void* data, size_t size) -> TFuture<ssize_t> {
        responseData.append(static_cast<const char*>(data), size);
        co_return size;
    };

    TResponse response(writer);
    response.SetHeader("Transfer-Encoding", "chunked");
    response.SetHeader("Trailer", "X-Rows, X-Seconds");

    bool completeBeforeEnd = true;
    [](TResponse& response, bool& completeBeforeEnd) -> TVoidTask {
        co_await response.SendHeaders();
        co_await response.WriteBodyChunk("Hello", 5);
        // Not ended yet: the client could not find the end of this response
        completeBeforeEnd = response.IsComplete();
        co_await response.WriteLastChunk({{"X-Rows", "1"}, {"X-Seconds", "0.5"}});
    } (response, completeBeforeEnd);

    std::string expectedResponse =
        "HTTP/1.1 200 OK\r\n"
        "Trailer: X-Rows, X-Seconds\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n"
        "5\r\n"
        "Hello\r\n"
        "0\r\n"
        "X-Rows: 1\r\n"
        "X-Seconds: 0.5\r\n"
        "\r\n";
    ASSERT_STREQ(responseData.c_str(), expectedResponse.c_str());
    ASSERT_FALSE(completeBeforeEnd);
    ASSERT_TRUE(response.IsComplete());
    ASSERT_FALSE(response.IsClosed());
}

namespace {

// True if `write` throws E when awaited.
template<typename E>
bool Throws(std::function<TFuture<void>()> write) {
    bool thrown = false;
    [](std::function<TFuture<void>()>& write, bool& thrown) -> TVoidTask {
        try {
            co_await write();
        } catch (const E&) {
            thrown = true;
        }
    } (write, thrown);
    return thrown;
}

} // namespace

void test_http_response_handling_last_chunk_misuse() {
    std::string responseData;
    auto writer = [&](const void* data, size_t size) -> TFuture<ssize_t> {
        responseData.append(static_cast<const char*>(data), size);
        co_return size;
    };

    // A body that is not chunked has no last chunk
    TResponse plain(writer);
    plain.SetHeader("Content-Length", "0");
    ASSERT_TRUE(Throws<std::logic_error>([&] { return plain.WriteLastChunk(); }));
    ASSERT_TRUE(responseData.empty());
    ASSERT_TRUE(Throws<std::logic_error>([&] { return [](TResponse& r) -> TFuture<void> {
        co_await r.SendHeaders();
        co_await r.WriteLastChunk();
    }(plain); }));

    // Nothing may follow the last chunk: a keep-alive client would read it as the next response
    responseData.clear();
    TResponse chunked(writer);
    chunked.SetHeader("Transfer-Encoding", "chunked");
    [](TResponse& response) -> TVoidTask {
        co_await response.WriteBodyFull("a");
    } (chunked);
    const std::string ended = responseData;
    ASSERT_TRUE(ended.ends_with("1\r\na\r\n0\r\n\r\n"));
    ASSERT_TRUE(Throws<std::logic_error>([&] { return chunked.WriteBodyChunk("b", 1); }));
    ASSERT_TRUE(Throws<std::logic_error>([&] { return chunked.WriteBodyChunk("", 0); }));
    ASSERT_TRUE(Throws<std::logic_error>([&] { return chunked.WriteLastChunk(); }));
    ASSERT_STREQ(responseData.c_str(), ended.c_str());
}

void test_http_response_field_validation() {
    std::string responseData;
    auto writer = [&](const void* data, size_t size) -> TFuture<ssize_t> {
        responseData.append(static_cast<const char*>(data), size);
        co_return size;
    };

    // CR or LF in a value would split the response
    TResponse badHeader(writer);
    badHeader.SetHeader("X-Note", "a\r\n\r\nHTTP/1.1 200 OK");
    ASSERT_TRUE(Throws<std::invalid_argument>([&] { return badHeader.SendHeaders(); }));
    ASSERT_TRUE(responseData.empty());

    TResponse response(writer);
    response.SetHeader("Transfer-Encoding", "chunked");
    [](TResponse& response) -> TVoidTask {
        co_await response.SendHeaders();
    } (response);
    const std::string headers = responseData;
    for (const auto& [name, value] : std::vector<std::pair<std::string, std::string>>{
        {"X-Error", "bad\r\n\r\nHTTP/1.1 200 OK"}, {"X-Error", std::string("a\0b", 3)}, {"", "v"}, {"X Error", "v"}})
    {
        ASSERT_TRUE(Throws<std::invalid_argument>([&] { return response.WriteLastChunk({{name, value}}); })) << name;
    }
    // Nothing was written, and the body can still end
    ASSERT_STREQ(responseData.c_str(), headers.c_str());
    ASSERT_FALSE(response.IsComplete());
    [](TResponse& response) -> TVoidTask {
        co_await response.WriteLastChunk({{"X-Error", "line one\tline two"}});
    } (response);
    ASSERT_STREQ(responseData.c_str(), (headers + "0\r\nX-Error: line one\tline two\r\n\r\n").c_str());
}

void test_http_response_handling_chunked_body_full() {
    std::string responseData;
    auto writer = [&](const void* data, size_t size) -> TFuture<ssize_t> {
        responseData.append(static_cast<const char*>(data), size);
        co_return size;
    };

    TResponse response(writer);
    response.SetHeader("Transfer-Encoding", "chunked");

    [](TResponse& response) -> TVoidTask {
        co_await response.WriteBodyFull("Hi");
    } (response);

    // The full body ends with the last chunk
    std::string expectedResponse =
        "HTTP/1.1 200 OK\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n"
        "2\r\n"
        "Hi\r\n"
        "0\r\n"
        "\r\n";
    ASSERT_STREQ(responseData.c_str(), expectedResponse.c_str());
    ASSERT_TRUE(response.IsComplete());
}

void test_http_headers_case_insensitive() {
    std::string headerPart =
        "POST /x HTTP/1.1\r\n"
        "host: localhost\r\n"
        "CONTENT-LENGTH: 5\r\n"
        "transfer-Encoding: identity\r\n"
        "cOnNeCtIoN: close\r\n"
        "\r\n";
    auto bodyReader = [](char* buffer, size_t size) -> TFuture<ssize_t> {
        size_t n = std::min<size_t>(size, 5);
        std::memcpy(buffer, "Hello", n);
        co_return n;
    };
    TRequest request(std::move(headerPart), bodyReader);

    const auto& headers = request.Headers();
    ASSERT_TRUE(headers.find("Host") != headers.end());
    ASSERT_TRUE(headers.find("HOST") != headers.end());
    ASSERT_TRUE(headers.find("content-length")->second == "5");
    ASSERT_TRUE(headers.find("Transfer-Encoding")->second == "identity");
    ASSERT_TRUE(headers.find("Connection")->second == "close");
    ASSERT_TRUE(request.RequireConnectionClose());
    ASSERT_TRUE(headers.size() == 4);

    std::string body;
    [](TRequest& request, std::string& body) -> TVoidTask {
        body = co_await request.ReadBodyFull();
    } (request, body);
    ASSERT_STREQ(body.c_str(), "Hello");
}

void test_http_response_headers_case_insensitive() {
    std::string responseData;
    auto writer = [&](const void* data, size_t size) -> TFuture<ssize_t> {
        responseData.append(static_cast<const char*>(data), size);
        co_return size;
    };

    TResponse response(writer);
    response.SetHeader("Content-Type", "text/plain");
    response.SetHeader("content-type", "text/html");
    response.SetHeader("CONNECTION", "close");

    [](TResponse& response) -> TVoidTask {
        co_await response.WriteBodyFull("Hi");
    } (response);

    // One entry per name, first spelling kept, last value wins;
    // Content-Length is not added twice and Connection: close is recognized.
    std::string expectedResponse =
        "HTTP/1.1 200 OK\r\n"
        "CONNECTION: close\r\n"
        "Content-Length: 2\r\n"
        "Content-Type: text/html\r\n"
        "\r\n"
        "Hi";
    ASSERT_STREQ(responseData.c_str(), expectedResponse.c_str());
    ASSERT_TRUE(response.IsClosed());
}

namespace {

// Delivers the given chunks one per ReadSome; reports a closed connection
// when they run out, so a missed delimiter fails the test instead of hanging it.
struct TChunkedSocket {
    std::deque<std::string> Chunks;

    TFuture<ssize_t> ReadSome(void* data, size_t size) {
        if (Chunks.empty()) {
            co_return 0;
        }
        auto& chunk = Chunks.front();
        size_t n = std::min(size, chunk.size());
        std::memcpy(data, chunk.data(), n);
        chunk.erase(0, n);
        if (chunk.empty()) {
            Chunks.pop_front();
        }
        co_return n;
    }
};

// Reads up to the delimiter from the given chunks and then the rest of the data.
void CheckReadUntil(std::deque<std::string> chunks, const std::string& delimiter,
                    const std::string& expected, const std::string& rest)
{
    TChunkedSocket socket{std::move(chunks)};
    std::string got, gotRest;
    bool failed = false;
    auto task = [](TChunkedSocket& socket, const std::string& delimiter, std::string& got,
                   std::string& gotRest, size_t restSize, bool& failed) -> TFuture<void>
    {
        TByteReader<TChunkedSocket> reader(socket);
        try {
            got = co_await reader.ReadUntil(delimiter);
            gotRest.resize(restSize);
            co_await reader.Read(gotRest.data(), restSize);
        } catch (const std::exception&) {
            failed = true;
        }
    }(socket, delimiter, got, gotRest, rest.size(), failed);
    ASSERT_TRUE(task.done());
    ASSERT_FALSE(failed);
    ASSERT_TRUE(got == expected);
    ASSERT_TRUE(gotRest == rest);
}

} // namespace

void test_byte_reader_read_until_split_two_chunks() {
    const std::string delimiter = "\r\n\r\n";
    const std::string head = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
    const std::string rest = "BODY";
    const std::string data = head + rest;
    for (size_t i = 1; i < data.size(); ++i) {
        ASSERT_NO_FATAL_FAILURE(CheckReadUntil({data.substr(0, i), data.substr(i)}, delimiter, head, rest));
    }
}

void test_byte_reader_read_until_byte_by_byte() {
    const std::string head = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
    const std::string rest = "BODY";
    std::deque<std::string> chunks;
    for (char c : head + rest) {
        chunks.emplace_back(1, c);
    }
    ASSERT_NO_FATAL_FAILURE(CheckReadUntil(std::move(chunks), "\r\n\r\n", head, rest));
}

void test_byte_reader_read_until_1024_boundary() {
    const std::string delimiter = "\r\n\r\n";
    const std::string rest = "BODY";
    // The delimiter starts at offset 1010..1030, covering every split around the
    // 1024-byte read of ReadUntil
    for (size_t size = 1010; size <= 1030; ++size) {
        std::string head = std::string(size, 'x') + delimiter;
        ASSERT_NO_FATAL_FAILURE(CheckReadUntil({head + rest}, delimiter, head, rest));
    }
}

void test_byte_reader_read_until_two_delimiters() {
    TChunkedSocket socket{{"line1\r", "\nline2\r\n", "tail"}};
    std::string line1, line2;
    auto task = [](TChunkedSocket& socket, std::string& line1, std::string& line2) -> TFuture<void> {
        TByteReader<TChunkedSocket> reader(socket);
        line1 = co_await reader.ReadUntil("\r\n");
        line2 = co_await reader.ReadUntil("\r\n");
    }(socket, line1, line2);
    ASSERT_TRUE(task.done());
    ASSERT_TRUE(line1 == "line1\r\n");
    ASSERT_TRUE(line2 == "line2\r\n");
}

void test_byte_reader_read_until_empty_delimiter() {
    TChunkedSocket socket{{"abc"}};
    std::string empty1, empty2, rest;
    bool failed = false;
    auto task = [](TChunkedSocket& socket, std::string& empty1, std::string& empty2,
                   std::string& rest, bool& failed) -> TFuture<void>
    {
        TByteReader<TChunkedSocket> reader(socket);
        try {
            // Empty buffer
            empty1 = co_await reader.ReadUntil("");
            char buf[3];
            co_await reader.Read(buf, 1);
            rest.assign(buf, 1);
            // Non-empty buffer: the read of 3 bytes left "bc" buffered
            empty2 = co_await reader.ReadUntil("");
            co_await reader.Read(buf, 2);
            rest.append(buf, 2);
        } catch (const std::exception&) {
            failed = true;
        }
    }(socket, empty1, empty2, rest, failed);
    ASSERT_TRUE(task.done());
    ASSERT_FALSE(failed);
    ASSERT_TRUE(empty1.empty());
    ASSERT_TRUE(empty2.empty());
    ASSERT_TRUE(rest == "abc");
}

// A read larger than the 1 KiB read-ahead of ReadUntil goes straight to the caller's buffer.
void test_byte_reader_read_some_direct() {
    const std::string data(64 * 1024, 'x');
    TChunkedSocket socket{{"head\r\n" + data}};
    std::string head;
    ssize_t first = 0, second = 0;
    auto task = [](TChunkedSocket& socket, std::string& head, ssize_t& first, ssize_t& second) -> TFuture<void> {
        TByteReader<TChunkedSocket> reader(socket);
        std::vector<char> buffer(128 * 1024);
        head = co_await reader.ReadUntil("\r\n");
        // The rest of the read-ahead, then the socket
        first = co_await reader.ReadSome(buffer.data(), buffer.size());
        second = co_await reader.ReadSome(buffer.data(), buffer.size());
    }(socket, head, first, second);
    ASSERT_TRUE(task.done());
    task.await_resume();
    EXPECT_EQ(head, "head\r\n");
    EXPECT_EQ(first, 1024 - 6);
    EXPECT_EQ(static_cast<size_t>(first + second), data.size());
}

void test_byte_reader_read_until_max_size() {
    auto readUntil = [](const std::string& data, size_t maxSize) {
        TChunkedSocket socket{{data}};
        std::string result;
        auto task = [](TChunkedSocket& socket, size_t maxSize, std::string& result) -> TFuture<void> {
            TByteReader<TChunkedSocket> reader(socket);
            try {
                result = co_await reader.ReadUntil("\r\n\r\n", maxSize);
            } catch (const std::runtime_error& ex) {
                result = std::string("error: ") + ex.what();
            }
        }(socket, maxSize, result);
        EXPECT_TRUE(task.done());
        return result;
    };

    const std::string head = std::string(5000, 'x') + "\r\n\r\n";
    EXPECT_EQ(readUntil(head + "rest", head.size()), head);
    EXPECT_EQ(readUntil(head + "rest", head.size() - 1), "error: No delimiter within 5003 bytes");
    // Fails at the limit, not when the connection closes
    EXPECT_EQ(readUntil(std::string(100000, 'x'), 2048), "error: No delimiter within 2048 bytes");
}

void test_http_server_header_split_between_writes() {
    using TSocket = TDefaultPoller::TSocket;

    struct TRouter : IRouter {
        TFuture<void> HandleRequest(TRequest&, TResponse& response) override {
            response.SetStatus(200);
            co_await response.SendHeaders();
            co_await response.WriteBodyFull("ok");
        }
    } router;

    TLoop<TDefaultPoller> loop;
    auto& poller = loop.Poller();

    TAddress serverAddr{"127.0.0.1", GetFreePort()};
    TSocket listener(poller, serverAddr.Domain());
    listener.Bind(serverAddr);
    listener.Listen();

    TWebServer<TSocket> server(std::move(listener), router);
    {
        // The detached accept loop never finishes, its frame is intentionally left suspended
#if defined(__SANITIZE_ADDRESS__) && defined(__linux__)
        __lsan::ScopedDisabler lsanDisabler;
#endif
        server.Start();
    }

    TSocket client(poller, serverAddr.Domain());
    std::string response;
    auto task = [](TSocket& client, TAddress& addr, TPollerBase& poller, std::string& response) -> TFuture<void> {
        co_await client.Connect(addr);
        TByteWriter writer(client);
        const std::string first = "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n";
        const std::string second = "\r\n";
        co_await writer.Write(first.data(), first.size());
        co_await poller.Sleep(std::chrono::milliseconds(50));
        co_await writer.Write(second.data(), second.size());
        char buf[1024];
        while (response.find("ok") == std::string::npos) {
            auto n = co_await client.ReadSome(buf, sizeof(buf));
            if (n <= 0) {
                break;
            }
            response.append(buf, n);
        }
    }(client, serverAddr, poller, response);

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!task.done() && std::chrono::steady_clock::now() < deadline) {
        loop.Step();
    }
    ASSERT_TRUE(task.done());
    ASSERT_TRUE(response.find("HTTP/1.1 200") == 0);
    ASSERT_TRUE(response.find("ok") != std::string::npos);
}

namespace {

struct TWriteBodyFullRouter : IRouter {
    bool SendHeadersFirst = false;

    TFuture<void> HandleRequest(TRequest&, TResponse& response) override {
        response.SetStatus(200);
        if (SendHeadersFirst) {
            response.SetHeader("Content-Length", "5");
            co_await response.SendHeaders();
        }
        co_await response.WriteBodyFull("hello");
    }
};

} // namespace

void test_http_write_body_full() {
    using TSocket = TDefaultPoller::TSocket;

    TWriteBodyFullRouter router;
    TLoop<TDefaultPoller> loop;
    auto& poller = loop.Poller();

    TAddress serverAddr{"127.0.0.1", GetFreePort()};
    TSocket listener(poller, serverAddr.Domain());
    listener.Bind(serverAddr);
    listener.Listen();

    TWebServer<TSocket> server(std::move(listener), router);
    {
        // The detached accept loop never finishes, its frame is intentionally left suspended
#if defined(__SANITIZE_ADDRESS__) && defined(__linux__)
        __lsan::ScopedDisabler lsanDisabler;
#endif
        server.Start();
    }

    auto fetch = [&](const std::string& path) {
        TSocket client(poller, serverAddr.Domain());
        std::string raw;
        auto task = [](TSocket& client, TAddress& addr, TPollerBase& poller, const std::string& path, std::string& raw) -> TFuture<void> {
            co_await client.Connect(addr);
            TByteWriter writer(client);
            const std::string first = "GET " + path + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n";
            const std::string second = "\r\n";
            co_await writer.Write(first.data(), first.size());
            co_await poller.Sleep(std::chrono::milliseconds(50));
            co_await writer.Write(second.data(), second.size());
            char buf[1024];
            while (raw.find("hello") == std::string::npos) {
                auto n = co_await client.ReadSome(buf, sizeof(buf));
                if (n <= 0) {
                    break;
                }
                raw.append(buf, n);
            }
        }(client, serverAddr, poller, path, raw);

        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!task.done() && std::chrono::steady_clock::now() < deadline) {
            loop.Step();
        }
        EXPECT_TRUE(task.done());
        return raw;
    };

    const std::string expected =
        "HTTP/1.1 200 OK\r\n"
        "Content-Length: 5\r\n"
        "\r\n"
        "hello";
    // WriteBodyFull sends the headers itself
    ASSERT_STREQ(fetch("/").c_str(), expected.c_str());
    // SendHeaders first, then WriteBodyFull: the same bytes, headers not duplicated
    router.SendHeadersFirst = true;
    ASSERT_STREQ(fetch("/").c_str(), expected.c_str());
}

// A body cut by a closed connection is an error, never the end of the body.
void test_http_request_body_cut() {
    struct TOutcome {
        std::string Body;
        bool Failed = false;
    };

    // Reads the body the way the server wires it: TByteReader over a scripted socket.
    auto readBody = [](const std::string& head, std::deque<std::string> chunks, bool full) {
        TChunkedSocket socket{std::move(chunks)};
        TByteReader<TChunkedSocket> reader(socket);
        auto bodyReader = [&](char* buffer, size_t size) -> TFuture<ssize_t> {
            co_return co_await reader.ReadSome(buffer, size);
        };
        auto chunkHeaderReader = [&]() -> TFuture<std::string> {
            co_return co_await reader.ReadUntil("\r\n");
        };
        TRequest request(std::string(head), bodyReader, chunkHeaderReader);
        TOutcome outcome;
        auto task = [](TRequest& request, TOutcome& outcome, bool full) -> TFuture<void> {
            try {
                if (full) {
                    outcome.Body = co_await request.ReadBodyFull();
                } else {
                    char buffer[16];
                    ssize_t size;
                    while ((size = co_await request.ReadBodySome(buffer, sizeof(buffer))) > 0) {
                        outcome.Body.append(buffer, size);
                    }
                }
            } catch (const std::exception&) {
                outcome.Failed = true;
            }
        }(request, outcome, full);
        EXPECT_TRUE(task.done());
        return outcome;
    };

    const std::string contentLength = "POST / HTTP/1.1\r\nContent-Length: 10\r\n\r\n";
    const std::string chunked = "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n";
    for (bool full : {true, false}) {
        // Closed before Content-Length bytes arrived.
        EXPECT_TRUE(readBody(contentLength, {"abc"}, full).Failed);
        // Closed in the middle of a chunk.
        EXPECT_TRUE(readBody(chunked, {"5\r\nHe"}, full).Failed);
        // Closed in the middle of a later chunk.
        EXPECT_TRUE(readBody(chunked, {"5\r\nHello\r\n6\r\n Wor"}, full).Failed);

        auto whole = readBody(contentLength, {"0123456789"}, full);
        EXPECT_FALSE(whole.Failed);
        EXPECT_EQ(whole.Body, "0123456789");
        whole = readBody(chunked, {"5\r\nHello\r\n0\r\n\r\n"}, full);
        EXPECT_FALSE(whole.Failed);
        EXPECT_EQ(whole.Body, "Hello");
    }

    // A 0-byte read of an unread body is not an end-of-body.
    for (const std::string& head : {contentLength, chunked}) {
        TChunkedSocket socket{{"5\r\nHello\r\n0\r\n\r\n"}};
        TByteReader<TChunkedSocket> reader(socket);
        auto bodyReader = [&](char* buffer, size_t size) -> TFuture<ssize_t> {
            co_return co_await reader.ReadSome(buffer, size);
        };
        auto chunkHeaderReader = [&]() -> TFuture<std::string> {
            co_return co_await reader.ReadUntil("\r\n");
        };
        TRequest request(std::string(head), bodyReader, chunkHeaderReader);
        ssize_t size = -2;
        auto task = [](TRequest& request, ssize_t& size) -> TFuture<void> {
            char buffer[1];
            size = co_await request.ReadBodySome(buffer, 0);
        }(request, size);
        EXPECT_TRUE(task.done());
        EXPECT_EQ(size, 0);
        EXPECT_FALSE(request.BodyConsumed());
    }
}

// The CR and LF after a chunk may arrive in different reads.
void test_http_request_chunk_crlf_split() {
    const std::string head = "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n";
    const std::string body = "5\r\nHello\r\n6\r\n World\r\n0\r\n\r\n";

    // Reads the body the way the server wires it: TByteReader over a scripted socket.
    auto readBody = [&](std::deque<std::string> chunks) {
        TChunkedSocket socket{std::move(chunks)};
        TByteReader<TChunkedSocket> reader(socket);
        auto bodyReader = [&](char* buffer, size_t size) -> TFuture<ssize_t> {
            co_return co_await reader.ReadSome(buffer, size);
        };
        auto chunkHeaderReader = [&]() -> TFuture<std::string> {
            co_return co_await reader.ReadUntil("\r\n");
        };
        TRequest request(std::string(head), bodyReader, chunkHeaderReader);
        std::string result;
        auto task = [](TRequest& request, std::string& result) -> TFuture<void> {
            try {
                result = co_await request.ReadBodyFull();
            } catch (const std::exception& ex) {
                result = std::string("error: ") + ex.what();
            }
        }(request, result);
        EXPECT_TRUE(task.done());
        return result;
    };

    for (size_t i = 1; i < body.size(); ++i) {
        EXPECT_EQ(readBody({body.substr(0, i), body.substr(i)}), "Hello World") << "split at " << i;
    }
    // Three reads, so that the CR and the LF can each arrive alone.
    for (size_t i = 1; i < body.size(); ++i) {
        for (size_t j = i + 1; j < body.size(); ++j) {
            EXPECT_EQ(readBody({body.substr(0, i), body.substr(i, j - i), body.substr(j)}), "Hello World")
                << "splits at " << i << " and " << j;
        }
    }
}

// Trailers after the last chunk are parsed, not taken for a broken body.
void test_http_request_trailers() {
    using TFields = std::map<std::string, std::string>;
    // The body or "error", and the trailers
    auto readBody = [](const std::string& body) {
        TChunkedSocket socket{{body}};
        TByteReader<TChunkedSocket> reader(socket);
        auto bodyReader = [&](char* buffer, size_t size) -> TFuture<ssize_t> {
            co_return co_await reader.ReadSome(buffer, size);
        };
        auto chunkHeaderReader = [&]() -> TFuture<std::string> {
            co_return co_await reader.ReadUntil("\r\n");
        };
        TRequest request("POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n", bodyReader, chunkHeaderReader);
        EXPECT_TRUE(request.HasBody());
        std::string result;
        auto task = [](TRequest& request, std::string& result) -> TFuture<void> {
            try {
                result = co_await request.ReadBodyFull();
            } catch (const std::runtime_error&) {
                result = "error";
            }
        }(request, result);
        EXPECT_TRUE(task.done());
        return std::make_pair(result, TFields(request.Trailers().begin(), request.Trailers().end()));
    };

    auto [body, trailers] = readBody("5\r\nHello\r\n0\r\nX-Rows: 1\r\nx-seconds:\t0.5\r\n\r\n");
    EXPECT_EQ(body, "Hello");
    EXPECT_EQ(trailers, (TFields{{"X-Rows", "1"}, {"x-seconds", "0.5"}}));
    // Closed in the trailers
    EXPECT_EQ(readBody("5\r\nHello\r\n0\r\nX-Rows: 1\r\n").first, "error");
}

// Content-Length and chunk sizes must be whole numbers that fit size_t.
void test_http_request_size_parsing() {
    auto readChunked = [](const std::string& body) {
        TChunkedSocket socket{{body}};
        TByteReader<TChunkedSocket> reader(socket);
        auto bodyReader = [&](char* buffer, size_t size) -> TFuture<ssize_t> {
            co_return co_await reader.ReadSome(buffer, size);
        };
        auto chunkHeaderReader = [&]() -> TFuture<std::string> {
            co_return co_await reader.ReadUntil("\r\n");
        };
        TRequest request("POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n", bodyReader, chunkHeaderReader);
        std::string result;
        auto task = [](TRequest& request, std::string& result) -> TFuture<void> {
            try {
                result = co_await request.ReadBodyFull();
            } catch (const std::runtime_error&) {
                result = "error";
            }
        }(request, result);
        EXPECT_TRUE(task.done());
        return result;
    };

    auto parseLength = [](const std::string& value) {
        try {
            TRequest request("POST / HTTP/1.1\r\nContent-Length: " + value + "\r\n\r\n", {}, {});
            return true;
        } catch (const std::runtime_error&) {
            return false;
        }
    };

    for (const char* bad : {"-1", "+1", "12abc", "1 2", "12\r", "12\n", "", "abc", "99999999999999999999999"}) {
        EXPECT_FALSE(parseLength(bad)) << bad;
    }
    for (const char* good : {"0", "12", "3000000000", "12 "}) {
        EXPECT_TRUE(parseLength(good)) << good;
    }

    for (const char* bad : {"5x", "-5", "+5", "0x5", " 5", "5\n", "5\r", "", "zz", "ffffffffffffffffffff"}) {
        EXPECT_EQ(readChunked(std::string(bad) + "\r\nHello\r\n0\r\n\r\n"), "error") << bad;
    }
    EXPECT_EQ(readChunked("5\r\nHello\r\n0\r\n\r\n"), "Hello");
    EXPECT_EQ(readChunked("A\r\n0123456789\r\n0\r\n\r\n"), "0123456789");
    EXPECT_EQ(readChunked("5;name=value\r\nHello\r\n0\r\n\r\n"), "Hello");
    EXPECT_EQ(readChunked("5 ;ext\r\nHello\r\n0;last\r\n\r\n"), "Hello");
}

// A chunked body ended with WriteLastChunk keeps the connection for the next request;
// one the handler leaves unended closes it, so its client sees an incomplete response.
void test_http_server_chunked_keep_alive() {
    using TSocket = TDefaultPoller::TSocket;

    struct TRouter : IRouter {
        TFuture<void> HandleRequest(TRequest& request, TResponse& response) override {
            response.SetHeader("Transfer-Encoding", "chunked");
            if (request.Uri().Path() == "/ended") {
                response.SetHeader("Trailer", "X-Rows");
                co_await response.SendHeaders();
                co_await response.WriteBodyChunk("hello", 5);
                co_await response.WriteLastChunk({{"X-Rows", "1"}});
            } else {
                co_await response.SendHeaders();
                co_await response.WriteBodyChunk("partial", 7);
            }
        }
    } router;

    TLoop<TDefaultPoller> loop;
    auto& poller = loop.Poller();

    TAddress serverAddr{"127.0.0.1", GetFreePort()};
    TSocket listener(poller, serverAddr.Domain());
    listener.Bind(serverAddr);
    listener.Listen();

    TWebServer<TSocket> server(std::move(listener), router);
    {
        // The detached accept loop never finishes, its frame is intentionally left suspended
#if defined(__SANITIZE_ADDRESS__) && defined(__linux__)
        __lsan::ScopedDisabler lsanDisabler;
#endif
        server.Start();
    }

    const std::string ended =
        "HTTP/1.1 200 OK\r\n"
        "Trailer: X-Rows\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n"
        "5\r\n"
        "hello\r\n"
        "0\r\n"
        "X-Rows: 1\r\n"
        "\r\n";
    const std::string unended =
        "HTTP/1.1 200 OK\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n"
        "7\r\n"
        "partial\r\n";

    TSocket client(poller, serverAddr.Domain());
    std::string first, second;
    auto task = [](TSocket& client, TAddress& addr, const std::string& ended, std::string& first, std::string& second)
        -> TFuture<void>
    {
        co_await client.Connect(addr);
        TByteWriter writer(client);
        char buf[1024];
        const std::string request1 = "GET /ended HTTP/1.1\r\nHost: localhost\r\n\r\n";
        co_await writer.Write(request1.data(), request1.size());
        while (first.size() < ended.size()) {
            auto n = co_await client.ReadSome(buf, sizeof(buf));
            if (n <= 0) {
                co_return;
            }
            first.append(buf, n);
        }
        // The same connection: the first response has ended
        const std::string request2 = "GET /unended HTTP/1.1\r\nHost: localhost\r\n\r\n";
        co_await writer.Write(request2.data(), request2.size());
        // Until the server closes the connection
        while (true) {
            auto n = co_await client.ReadSome(buf, sizeof(buf));
            if (n <= 0) {
                break;
            }
            second.append(buf, n);
        }
    }(client, serverAddr, ended, first, second);

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!task.done() && std::chrono::steady_clock::now() < deadline) {
        loop.Step();
    }
    ASSERT_TRUE(task.done());
    ASSERT_STREQ(first.c_str(), ended.c_str());
    ASSERT_STREQ(second.c_str(), unended.c_str());
}

// A handler that waits for its client to hang up, as one that stops work nobody
// waits for. Pollers without remote hang-up reports throw instead.
template<typename TPoller>
void test_http_server_wait_hang_up() {
    using TSocket = typename TPoller::TSocket;

    struct TRouter : IRouter {
        bool Started = false;
        bool HungUp = false;
        bool Unsupported = false;

        TFuture<void> HandleRequest(TRequest& request, TResponse&) override {
            Started = true;
            try {
                co_await request.WaitHangUp();
                HungUp = true;
            } catch (const std::system_error& ex) {
                Unsupported = ex.code() == std::errc::operation_not_supported;
            }
        }
    } router;

    TLoop<TPoller> loop;
    auto& poller = loop.Poller();

    TAddress serverAddr{"127.0.0.1", GetFreePort()};
    TSocket listener(poller, serverAddr.Domain());
    listener.Bind(serverAddr);
    listener.Listen();

    TWebServer<TSocket> server(std::move(listener), router);
    {
        // The detached accept loop never finishes, its frame is intentionally left suspended
#if defined(__SANITIZE_ADDRESS__) && defined(__linux__)
        __lsan::ScopedDisabler lsanDisabler;
#endif
        server.Start();
    }

    TSocket client(poller, serverAddr.Domain());
    auto task = [](TSocket& client, TAddress& addr) -> TFuture<void> {
        co_await client.Connect(addr);
        TByteWriter writer(client);
        // The connection's handler then ends with the router instead of waiting for another request.
        const std::string request = "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
        co_await writer.Write(request.data(), request.size());
    }(client, serverAddr);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!(task.done() && router.Started) && std::chrono::steady_clock::now() < deadline) {
        loop.Step();
    }
    ASSERT_TRUE(task.done() && router.Started);
    task.await_resume();
    ASSERT_FALSE(router.HungUp);
    client.Close();
    while (!router.HungUp && !router.Unsupported && std::chrono::steady_clock::now() < deadline) {
        loop.Step();
    }
    ASSERT_EQ(router.HungUp, poller.SupportsRemoteHup());
    ASSERT_EQ(router.Unsupported, !poller.SupportsRemoteHup());
}

#define TEST_SUITE_NAME "test_http"

int main(int argc, char** argv) {
    TInitializer init;

    testing::InitGoogleTest(&argc, argv);

    ADD_TEST(unit_test, test_http_uri_parsing);
    ADD_TEST(unit_test, test_http_request_handling_basic);
    ADD_TEST(unit_test, test_http_request_handling_advanced);
    ADD_TEST(unit_test, test_http_request_handling_2requests_in_1buffer);
    ADD_TEST(unit_test, test_http_request_handling_chunked_body);
    ADD_TEST(unit_test, test_http_headers_case_insensitive);
    ADD_TEST(unit_test, test_http_response_headers_case_insensitive);
    ADD_TEST(unit_test, test_http_response_handling_basic);
    ADD_TEST(unit_test, test_http_response_handling_chunked);
    ADD_TEST(unit_test, test_http_response_handling_last_chunk_with_trailers);
    ADD_TEST(unit_test, test_http_response_handling_chunked_body_full);
    ADD_TEST(unit_test, test_http_response_handling_last_chunk_misuse);
    ADD_TEST(unit_test, test_http_response_field_validation);
    ADD_TEST(unit_test, test_byte_reader_read_until_split_two_chunks);
    ADD_TEST(unit_test, test_byte_reader_read_until_byte_by_byte);
    ADD_TEST(unit_test, test_byte_reader_read_until_1024_boundary);
    ADD_TEST(unit_test, test_byte_reader_read_until_two_delimiters);
    ADD_TEST(unit_test, test_byte_reader_read_until_empty_delimiter);
    ADD_TEST(unit_test, test_byte_reader_read_some_direct);
    ADD_TEST(unit_test, test_byte_reader_read_until_max_size);
    ADD_TEST(unit_test, test_http_write_body_full);
    ADD_TEST(unit_test, test_http_server_header_split_between_writes);
    ADD_TEST(unit_test, test_http_request_body_cut);
    ADD_TEST(unit_test, test_http_request_chunk_crlf_split);
    ADD_TEST(unit_test, test_http_request_trailers);
    ADD_TEST(unit_test, test_http_request_size_parsing);
    ADD_TEST(unit_test, test_http_server_chunked_keep_alive);
    RegisterTest("test_http_server_wait_hang_up", "TSelect", test_http_server_wait_hang_up<TSelect>);
#if defined(__APPLE__) || defined(__FreeBSD__)
    RegisterTest("test_http_server_wait_hang_up", "TKqueue", test_http_server_wait_hang_up<TKqueue>);
#else
    RegisterTest("test_http_server_wait_hang_up", "TEPoll", test_http_server_wait_hang_up<TEPoll>);
#endif

    return RUN_ALL_TESTS();
}