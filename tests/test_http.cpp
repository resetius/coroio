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
// With Stall it waits forever instead, as a peer that sends nothing more.
struct TChunkedSocket {
    std::deque<std::string> Chunks;
    // Collects what is written
    std::string* Written = nullptr;
    bool Stall = false;

    TFuture<ssize_t> ReadSome(void* data, size_t size) {
        if (Chunks.empty()) {
            if (Stall) {
                co_await std::suspend_always{};
            }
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

    TFuture<ssize_t> WriteSome(const void* data, size_t size) {
        Written->append(static_cast<const char*>(data), size);
        co_return size;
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

// A request header block, chunk-size line or trailer line over MaxHeaderBlockSize is not buffered whole:
// the header block is answered with 431, the others close the connection.
void test_http_server_limits() {
    using TSocket = TDefaultPoller::TSocket;

    struct TRouter : IRouter {
        TFuture<void> HandleRequest(TRequest& request, TResponse& response) override {
            co_await response.WriteBodyFull(co_await request.ReadBodyFull());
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

    const std::string head = "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n";
    // `prefix` and the filler make exactly the limit, with no delimiter
    auto fill = [](const std::string& prefix) {
        return prefix + std::string(MaxHeaderBlockSize - prefix.size(), 'x');
    };
    const std::vector<std::string> requests = {
        fill("GET / HTTP/1.1\r\nX-Long: "),
        // Well past the limit, still sent while the server answers; it may only finish the connection
        fill("GET / HTTP/1.1\r\nX-Long: ") + std::string(2 * MaxHeaderBlockSize, 'x'),
        head + fill(""),
        head + "0\r\n" + fill("X-Long: "),
        // Within the limit; the server ends the connection, so no handler is left waiting
        "POST / HTTP/1.1\r\nConnection: close\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nHello\r\n0\r\nX-Rows: 1\r\n\r\n",
    };
    std::vector<std::string> answers(requests.size());
    auto task = [](TDefaultPoller& poller, TAddress& addr, const std::vector<std::string>& requests,
                   std::vector<std::string>& answers) -> TFuture<void>
    {
        for (size_t i = 0; i < requests.size(); ++i) {
            TSocket client(poller, addr.Domain());
            co_await client.Connect(addr);
            TByteWriter writer(client);
            // A server that has closed the connection may make the socket throw
            try {
                co_await writer.Write(requests[i].data(), requests[i].size());
                char buf[1024];
                // Until the server closes the connection or, within the limit, answers
                while (i + 1 < requests.size() || answers[i].find("Hello") == std::string::npos) {
                    auto n = co_await client.ReadSome(buf, sizeof(buf));
                    if (n <= 0) {
                        break;
                    }
                    answers[i].append(buf, n);
                }
            } catch (const std::exception&) {
            }
        }
    }(poller, serverAddr, requests, answers);

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!task.done() && std::chrono::steady_clock::now() < deadline) {
        loop.Step();
    }
    ASSERT_TRUE(task.done());
    EXPECT_TRUE(answers[0].starts_with("HTTP/1.1 431 Request Header Fields Too Large\r\n")) << answers[0];
    EXPECT_NE(answers[0].find("Connection: close\r\n"), std::string::npos) << answers[0];
    EXPECT_EQ(answers[2], "");
    EXPECT_EQ(answers[3], "");
    EXPECT_TRUE(answers[4].starts_with("HTTP/1.1 200 OK\r\n")) << answers[4];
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

namespace {

using TFields = std::map<std::string, std::string>;

// The result of a future that does not wait, as with a scripted socket.
template<typename T>
T Now(TFuture<T> future) {
    if (!future.done()) {
        throw std::logic_error("the future waits");
    }
    return future.await_resume();
}

// The data in pieces of `size` bytes, one per read of a scripted socket.
std::deque<std::string> Pieces(const std::string& data, size_t size) {
    std::deque<std::string> pieces;
    for (size_t pos = 0; pos < data.size(); pos += size) {
        pieces.push_back(data.substr(pos, size));
    }
    return pieces;
}

// A response as THttpClient reads it.
struct TFetched {
    int Status = 0;
    TFields Headers;
    std::string Body;
    TFields Trailers;
    // The text of the exception, if any
    std::string Error;
    bool Reusable = false;
};

// Sends a request to a peer that answers with `chunks` and reads the body `readSize` bytes at a time.
TFetched Fetch(std::deque<std::string> chunks, size_t readSize = 4096, std::string_view method = "GET") {
    std::string written;
    THttpClient<TChunkedSocket> client(TChunkedSocket{std::move(chunks), &written});
    TFetched fetched;
    auto task = [](THttpClient<TChunkedSocket>& client, TFetched& fetched, size_t readSize, std::string_view method)
        -> TFuture<void>
    {
        try {
            TResponse response = co_await client.Do(TRequest(method, "/", {{"Host", "localhost"}}));
            fetched.Status = response.StatusCode();
            fetched.Headers = TFields(response.Headers().begin(), response.Headers().end());
            std::vector<char> buffer(readSize);
            while (ssize_t size = co_await response.ReadBodySome(buffer.data(), buffer.size())) {
                fetched.Body.append(buffer.data(), size);
            }
            fetched.Trailers = TFields(response.Trailers().begin(), response.Trailers().end());
        } catch (const std::exception& ex) {
            fetched.Error = ex.what();
        }
    }(client, fetched, readSize, method);
    EXPECT_TRUE(task.done());
    fetched.Reusable = client.IsReusable();
    return fetched;
}

// True if the client refuses to send, and its response (if any) to read, after a failed or abandoned operation.
template<typename TClient>
TFuture<bool> Refuses(TClient& client, TResponse* response = nullptr) {
    bool readRefused = !response;
    bool sendRefused = false;
    char buffer[1];
    if (response) {
        try {
            co_await response->ReadBodySome(buffer, sizeof(buffer));
        } catch (const std::logic_error&) {
            readRefused = true;
        }
    }
    try {
        co_await client.Do(TRequest("GET", "/", {{"Host", "localhost"}}));
    } catch (const std::logic_error&) {
        sendRefused = true;
    }
    co_return readRefused && sendRefused && !client.IsReusable();
}

} // namespace

#ifdef HAVE_OPENSSL
// TLS composes by the socket type: every member compiles over TSslSocket.
template class NNet::THttpClient<NNet::TSslSocket<NNet::TDefaultPoller::TSocket>>;
#endif
// Instantiated in the main file, as GCC warns (-Wsubobject-linkage) when the vtable
// instantiates the coroutines of the header over a type of the anonymous namespace.
template class NNet::THttpClient<TChunkedSocket>;

// The request line, the headers and Content-Length; an invalid request is not sent.
void test_http_client_request() {
    const std::string noContent = "HTTP/1.1 204 No Content\r\n\r\n";
    std::string written;
    THttpClient<TChunkedSocket> client(TChunkedSocket{{noContent, noContent, noContent, noContent}, &written});

    TResponse response = Now(client.Do(TRequest("GET", "/path?a=1", {{"Host", "localhost"}})));
    EXPECT_EQ(written, "GET /path?a=1 HTTP/1.1\r\nHost: localhost\r\n\r\n");
    EXPECT_EQ(response.StatusCode(), 204);
    EXPECT_TRUE(response.BodyConsumed());
    EXPECT_TRUE(client.IsReusable());

    written.clear();
    TRequest request("POST", "/api/run?a=1", {{"Host", "localhost"}, {"Accept", "text/event-stream"}}, "SELECT 1");
    Now(client.Do(request));
    EXPECT_EQ(written,
        "POST /api/run?a=1 HTTP/1.1\r\nAccept: text/event-stream\r\nHost: localhost\r\nContent-Length: 8\r\n\r\nSELECT 1");
    // A built request reads as it is sent
    EXPECT_EQ(request.Method(), "POST");
    EXPECT_EQ(request.Uri().Path(), "/api/run");
    EXPECT_EQ(request.Headers().at("content-length"), "8");
    EXPECT_TRUE(request.HasBody());
    EXPECT_THROW(Now(request.ReadBodyFull()), std::logic_error);

    written.clear();
    const std::vector<std::pair<std::string, std::string>> invalid = {
        {"", "/"}, {"GE T", "/"}, {"GET\r\n", "/"}, {"GET", ""}, {"GET", "/a b"}, {"GET", "/\r\nX: y"},
        {"GET", std::string("/\0", 2)}};
    for (const auto& [method, target] : invalid) {
        EXPECT_THROW(TRequest bad(method, target, {{"Host", "localhost"}}), std::invalid_argument) << method << target;
    }
    EXPECT_THROW(TRequest bad("GET", "/", {{"Host", "localhost\r\nX: y"}}), std::invalid_argument);

    // The caller's Content-Length is kept
    Now(client.Do(TRequest("PUT", "/", {{"Host", "localhost"}, {"Content-Length", "2"}}, "ab")));
    EXPECT_EQ(written, "PUT / HTTP/1.1\r\nContent-Length: 2\r\nHost: localhost\r\n\r\nab");

    // An empty body is framed where content is expected; GET above has no Content-Length
    written.clear();
    Now(client.Do(TRequest("POST", "/", {{"Host", "localhost"}})));
    EXPECT_EQ(written, "POST / HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n");

    // A received request is refused: its body is not in it
    written.clear();
    auto bodyReader = [](char*, size_t) -> TFuture<ssize_t> { co_return 0; };
    TRequest received("POST / HTTP/1.1\r\nContent-Length: 5\r\n\r\n", bodyReader);
    EXPECT_THROW(Now(client.Do(received)), std::logic_error);
    EXPECT_TRUE(written.empty());
    EXPECT_TRUE(client.IsReusable());
}

// The status line, the framing of the body, and when the connection takes another request.
void test_http_client_response() {
    auto fetched = Fetch({"HTTP/1.1 200 OK\r\nContent-Length: 5\r\nX-Name:  value\r\n\r\nhello"}, 2);
    EXPECT_EQ(fetched.Status, 200);
    EXPECT_EQ(fetched.Headers, (TFields{{"Content-Length", "5"}, {"X-Name", "value"}}));
    EXPECT_EQ(fetched.Body, "hello");
    EXPECT_TRUE(fetched.Reusable);

    fetched = Fetch({"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                     "5\r\nHello\r\n6;name=value\r\n World\r\n0\r\nX-Rows: 2\r\nX-Seconds: 0.5\r\n\r\n"}, 3);
    EXPECT_EQ(fetched.Body, "Hello World");
    EXPECT_EQ(fetched.Trailers, (TFields{{"X-Rows", "2"}, {"X-Seconds", "0.5"}}));
    EXPECT_TRUE(fetched.Reusable);

    // Without a length the body lasts until the connection closes
    fetched = Fetch({"HTTP/1.1 200 OK\r\n\r\n", "until ", "close"});
    EXPECT_EQ(fetched.Error, "");
    EXPECT_EQ(fetched.Body, "until close");
    EXPECT_FALSE(fetched.Reusable);

    // No body, whatever the headers say
    fetched = Fetch({"HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n"}, 4096, "HEAD");
    EXPECT_EQ(fetched.Error, "");
    EXPECT_TRUE(fetched.Reusable);
    for (const char* status : {"204 No Content", "304 Not Modified"}) {
        fetched = Fetch({std::string("HTTP/1.1 ") + status + "\r\nContent-Length: 5\r\n\r\n"});
        EXPECT_EQ(fetched.Error, "") << status;
        EXPECT_EQ(fetched.Body, "") << status;
        EXPECT_TRUE(fetched.Reusable) << status;
    }

    // Interim responses are skipped
    fetched = Fetch({"HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 103 Early Hints\r\nLink: </a>\r\n\r\n"
                     "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok"});
    EXPECT_EQ(fetched.Status, 200);
    EXPECT_EQ(fetched.Headers, (TFields{{"Content-Length", "2"}}));
    EXPECT_EQ(fetched.Body, "ok");

    EXPECT_EQ(Fetch({"HTTP/1.1 404\r\nContent-Length: 0\r\n\r\n"}).Status, 404);

    // The server ends the connection
    EXPECT_FALSE(Fetch({"HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 0\r\n\r\n"}).Reusable);
    EXPECT_FALSE(Fetch({"HTTP/1.0 200 OK\r\nContent-Length: 0\r\n\r\n"}).Reusable);

    for (const char* line : {"HTTP/1.1 20 OK", "HTTP/1.1 2000 OK", "HTTP/1.1 -20 OK", "HTTP/1.1  200 OK",
                             "HTTP/1.1 200OK", "HTTP/2 200 OK", "HTTP/1.x 200 OK", "ICY 200 OK", "HTTP/1.1 099 Low", ""})
    {
        fetched = Fetch({std::string(line) + "\r\nContent-Length: 0\r\n\r\n"});
        EXPECT_TRUE(fetched.Error.starts_with("Invalid HTTP status line")) << line;
        EXPECT_FALSE(fetched.Reusable) << line;
    }
}

// Any part of the response may arrive split across reads, the CRLF after a chunk too.
void test_http_client_split_reads() {
    const std::string response = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                                 "5\r\nHello\r\n6\r\n World\r\n0\r\nX-Rows: 2\r\n\r\n";
    auto complete = [](std::deque<std::string> chunks) {
        auto fetched = Fetch(std::move(chunks), 4);
        return fetched.Error.empty() && fetched.Body == "Hello World" && fetched.Trailers == TFields{{"X-Rows", "2"}}
            && fetched.Reusable;
    };
    for (size_t i = 1; i < response.size(); ++i) {
        EXPECT_TRUE(complete({response.substr(0, i), response.substr(i)})) << "split at " << i;
        for (size_t j = i + 1; j < response.size(); ++j) {
            EXPECT_TRUE(complete({response.substr(0, i), response.substr(i, j - i), response.substr(j)}))
                << "splits at " << i << " and " << j;
        }
    }
}

// Content-Length and chunk sizes are whole numbers that fit size_t.
void test_http_client_size_parsing() {
    for (const char* bad : {"-1", "+1", "12abc", "1 2", "", "abc", "99999999999999999999999"}) {
        auto fetched = Fetch({std::string("HTTP/1.1 200 OK\r\nContent-Length: ") + bad + "\r\n\r\n"});
        EXPECT_EQ(fetched.Error, "Invalid Content-Length") << bad;
        EXPECT_FALSE(fetched.Reusable) << bad;
    }
    const std::string head = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
    for (const char* bad : {"5x", "-5", "+5", "0x5", " 5", "", "zz", "ffffffffffffffffffff"}) {
        auto fetched = Fetch({head + bad + "\r\nHello\r\n0\r\n\r\n"});
        EXPECT_EQ(fetched.Error, "Invalid chunk size") << bad;
        EXPECT_FALSE(fetched.Reusable) << bad;
    }
    EXPECT_EQ(Fetch({head + "A\r\n0123456789\r\n0\r\n\r\n"}).Body, "0123456789");
    EXPECT_EQ(Fetch({head + "5 ;ext\r\nHello\r\n0;last\r\n\r\n"}).Body, "Hello");
}

// A body cut by a closed connection is an error, never the end of the body.
void test_http_client_body_cut() {
    const std::string chunked = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nabc", "Connection closed before the end of the body"},
        {chunked + "5\r\nHe", "Connection closed before the end of the body"},
        {chunked + "5\r\nHello\r", "Connection closed before the end of the body"},
        {chunked + "5\r\nHello\r\n", "Connection closed"},
        {chunked + "5\r\nHello\r\n0\r\nX-Rows: 2\r\n", "Connection closed"},
        {"HTTP/1.1 200 OK\r\nContent-Length: 0\r\n", "Connection closed"},
    };
    for (const auto& [response, error] : cases) {
        auto fetched = Fetch({response});
        EXPECT_EQ(fetched.Error, error) << response;
        EXPECT_FALSE(fetched.Reusable) << response;
    }
}

// Header lines may be long; a header or trailer block over MaxHeaderBlockSize is an error, not truncated.
void test_http_client_header_limit() {
    const std::string start = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nX-Columns: ";
    const std::string end = "\r\n\r\n";
    const std::string value(MaxHeaderBlockSize - start.size() - end.size(), 'c');
    auto fetched = Fetch(Pieces(start + value + end + "ok", 1024));
    EXPECT_EQ(fetched.Error, "");
    EXPECT_EQ(fetched.Headers["X-Columns"], value);
    EXPECT_EQ(fetched.Body, "ok");

    fetched = Fetch(Pieces(start + value + "c" + end + "ok", 1024));
    EXPECT_EQ(fetched.Error, "No delimiter within 1048576 bytes");
    EXPECT_FALSE(fetched.Reusable);

    const std::string trailer = "X-Trailer: " + std::string(600 * 1024, 't') + "\r\n";
    fetched = Fetch(Pieces("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n" + trailer + trailer + "\r\n", 1024));
    EXPECT_EQ(fetched.Error, "Trailers exceed 1048576 bytes");
    EXPECT_FALSE(fetched.Reusable);
}

// Body bytes go from the socket straight into the caller's buffer, more than 1 KiB at a time.
void test_http_client_direct_read() {
    const std::string body(64 * 1024, 'b');
    const std::string head = "HTTP/1.1 200 OK\r\nContent-Length: 65536\r\n\r\n";
    std::string written;
    THttpClient<TChunkedSocket> client(TChunkedSocket{{head + body}, &written});
    TResponse response = Now(client.Do(TRequest("GET", "/", {{"Host", "localhost"}})));
    std::vector<char> buffer(body.size());
    // The rest of the 1 KiB read of the head, then the socket
    const ssize_t readAhead = 1024 - head.size();
    EXPECT_EQ(Now(response.ReadBodySome(buffer.data(), buffer.size())), readAhead);
    EXPECT_EQ(Now(response.ReadBodySome(buffer.data(), buffer.size())), static_cast<ssize_t>(body.size()) - readAhead);
    EXPECT_EQ(Now(response.ReadBodySome(buffer.data(), buffer.size())), 0);
    EXPECT_TRUE(client.IsReusable());
}

// A response reads its body through a live client, until the next request.
void test_http_client_response_lifetime() {
    const std::string ok = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
    std::string written;
    char buffer[4];
    auto client = std::make_unique<THttpClient<TChunkedSocket>>(TChunkedSocket{{ok, ok}, &written});
    TResponse first = Now(client->Do(TRequest("GET", "/", {{"Host", "localhost"}})));
    EXPECT_EQ(Now(first.ReadBodySome(buffer, sizeof(buffer))), 2);
    EXPECT_EQ(Now(first.ReadBodySome(buffer, sizeof(buffer))), 0);
    TResponse second = Now(client->Do(TRequest("GET", "/", {{"Host", "localhost"}})));
    EXPECT_THROW(Now(second.SendHeaders()), std::logic_error);
    EXPECT_THROW(Now(first.ReadBodySome(buffer, sizeof(buffer))), std::logic_error);
    client.reset();
    EXPECT_THROW(Now(second.ReadBodySome(buffer, sizeof(buffer))), std::logic_error);
    // A response to send has no body to read
    TResponse sent([](const void*, size_t size) -> TFuture<ssize_t> { co_return size; });
    EXPECT_THROW(Now(sent.ReadBodySome(buffer, sizeof(buffer))), std::logic_error);
}

// A pending Do() or ReadBodySome() may be destroyed wherever it waits; the connection is then unusable.
void test_http_client_abandon_scripted() {
    const std::string response = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nHello\r\n0\r\nX-Rows: 1\r\n\r\n";
    for (size_t sent = 0; sent < response.size(); ++sent) {
        std::string written;
        std::deque<std::string> chunks;
        if (sent > 0) {
            chunks.push_back(response.substr(0, sent));
        }
        // The peer sends `sent` bytes and then nothing
        THttpClient<TChunkedSocket> client(TChunkedSocket{std::move(chunks), &written, true});
        TRequest request("GET", "/", {{"Host", "localhost"}});
        std::optional<TResponse> response;
        {
            auto pending = client.Do(request);
            if (pending.done()) {
                response = pending.await_resume();
                char buffer[2];
                while (true) {
                    auto read = response->ReadBodySome(buffer, sizeof(buffer));
                    if (!read.done()) {
                        break;
                    }
                    ASSERT_GT(read.await_resume(), 0) << sent;
                }
            }
        }
        EXPECT_TRUE(Now(Refuses(client, response ? &*response : nullptr))) << sent;
    }
}

// Field values compare without case and without trailing whitespace.
void test_http_field_values() {
    auto fetched = Fetch({"HTTP/1.1 200 OK\r\nTransfer-Encoding: Chunked \r\n\r\n5\r\nHello\r\n0\r\n\r\n"});
    EXPECT_EQ(fetched.Error, "");
    EXPECT_EQ(fetched.Body, "Hello");
    EXPECT_TRUE(fetched.Reusable);
    EXPECT_FALSE(Fetch({"HTTP/1.1 200 OK\r\nConnection: Close \r\nContent-Length: 0\r\n\r\n"}).Reusable);
}

namespace {

std::string LargeBody() {
    std::string body(1 << 20, '\0');
    for (size_t i = 0; i < body.size(); ++i) {
        body[i] = static_cast<char>('a' + i % 26);
    }
    return body;
}

// The server side of the client tests.
struct TClientTestRouter: IRouter {
    explicit TClientTestRouter(TPollerBase& poller)
        : Poller(poller)
    { }

    TFuture<void> HandleRequest(TRequest& request, TResponse& response) override {
        ++Started;
        // Also when a write to a closed connection throws
        struct TFinish {
            size_t& Finished;
            ~TFinish() { ++Finished; }
        } finish{Finished};

        const std::string& path = request.Uri().Path();
        if (path == "/length") {
            co_await response.WriteBodyFull("hello");
        } else if (path == "/echo") {
            co_await response.WriteBodyFull(co_await request.ReadBodyFull());
        } else if (path == "/chunked") {
            response.SetHeader("Transfer-Encoding", "chunked");
            response.SetHeader("Trailer", "X-Rows");
            co_await response.SendHeaders();
            co_await response.WriteBodyChunk("Hello", 5);
            co_await response.WriteBodyChunk(" World", 6);
            co_await response.WriteLastChunk({{"X-Rows", "2"}});
        } else if (path == "/empty") {
            co_await response.WriteBodyFull("");
        } else if (path == "/large") {
            co_await response.WriteBodyFull(LargeBody());
        } else if (path == "/close") {
            // No length: the body ends with the connection
            response.SetHeader("Connection", "close");
            co_await response.SendHeaders();
            co_await response.WriteBodyChunk("bye", 3);
        } else if (path == "/endless") {
            response.SetHeader("Transfer-Encoding", "chunked");
            co_await response.SendHeaders();
            for (int i = 0; ; ++i) {
                const std::string event = "event " + std::to_string(i) + "\n";
                co_await response.WriteBodyChunk(event.data(), event.size());
                co_await Poller.Sleep(std::chrono::milliseconds(1));
            }
        } else if (path == "/cut") {
            // Without the last chunk the server closes the connection
            response.SetHeader("Transfer-Encoding", "chunked");
            co_await response.SendHeaders();
            co_await response.WriteBodyChunk("partial", 7);
        } else if (path == "/silent") {
            co_await WaitRelease();
            response.SetHeader("Connection", "close");
            co_await response.WriteBodyFull("late");
        } else if (path == "/stall") {
            response.SetHeader("Transfer-Encoding", "chunked");
            response.SetHeader("Connection", "close");
            co_await response.SendHeaders();
            co_await response.WriteBodyChunk("first", 5);
            co_await WaitRelease();
            co_await response.WriteLastChunk();
        }
    }

    TFuture<void> WaitRelease() {
        while (!Release) {
            co_await Poller.Sleep(std::chrono::milliseconds(1));
        }
    }

    TPollerBase& Poller;
    size_t Started = 0;
    size_t Finished = 0;
    // Lets /silent and /stall answer
    bool Release = false;
};

template<typename TPoller>
std::unique_ptr<TWebServer<typename TPoller::TSocket>> StartServer(TPoller& poller, const TAddress& address, IRouter& router) {
    typename TPoller::TSocket listener(poller, address.Domain());
    listener.Bind(address);
    listener.Listen();
    auto server = std::make_unique<TWebServer<typename TPoller::TSocket>>(std::move(listener), router);
    {
        // The detached accept loop never finishes, its frame is intentionally left suspended
#if defined(__SANITIZE_ADDRESS__) && defined(__linux__)
        __lsan::ScopedDisabler lsanDisabler;
#endif
        server->Start();
    }
    return server;
}

template<typename TPoller, typename TCondition>
bool StepUntil(TLoop<TPoller>& loop, TCondition condition) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!condition() && std::chrono::steady_clock::now() < deadline) {
        loop.Step();
    }
    return condition();
}

template<typename TPoller>
void Complete(TLoop<TPoller>& loop, TFuture<void>& task) {
    ASSERT_TRUE(StepUntil(loop, [&] { return task.done(); }));
    task.await_resume();
}

// Races `operation` with a timer, as a read timeout does: false if the timer won and destroyed it.
TFuture<bool> BeatsTimer(TPollerBase& poller, TFuture<void> operation) {
    bool completed = false;
    std::vector<TFuture<void>> race;
    race.push_back([](TFuture<void> operation, bool& completed) -> TFuture<void> {
        co_await operation;
        completed = true;
    }(std::move(operation), completed));
    race.push_back([](TPollerBase& poller) -> TFuture<void> {
        co_await poller.Sleep(std::chrono::milliseconds(50));
    }(poller));
    co_await Any(std::move(race));
    co_return completed;
}

} // namespace

// Requests to TWebServer on one connection with every body framing, then Connection: close from either side.
template<typename TPoller>
void test_http_client_server() {
    using TSocket = typename TPoller::TSocket;
    TLoop<TPoller> loop;
    TClientTestRouter router(loop.Poller());
    TAddress address{"127.0.0.1", GetFreePort()};
    auto server = StartServer(loop.Poller(), address, router);

    struct TResult {
        int Status = 0;
        std::string Body;
        TFields Trailers;
        bool Reusable = false;
    };
    std::vector<TResult> results;
    bool refused = false;
    auto task = [](TPoller& poller, TAddress address, std::vector<TResult>& results, bool& refused) -> TFuture<void> {
        TSocket socket(poller, address.Domain());
        co_await socket.Connect(address);
        auto client = std::make_unique<THttpClient<TSocket>>(std::move(socket));
        auto exchange = [&](std::string_view method, std::string_view target, size_t readSize,
            std::string_view body = {}, bool close = false) -> TFuture<void>
        {
            TResponseHeaders headers{{"Host", "localhost"}};
            if (close) {
                headers["Connection"] = "close";
            }
            TResponse response = co_await client->Do(TRequest(method, target, headers, body));
            TResult result;
            result.Status = response.StatusCode();
            std::vector<char> buffer(readSize);
            while (ssize_t size = co_await response.ReadBodySome(buffer.data(), buffer.size())) {
                result.Body.append(buffer.data(), size);
            }
            result.Trailers = TFields(response.Trailers().begin(), response.Trailers().end());
            result.Reusable = client->IsReusable();
            results.push_back(std::move(result));
        };
        co_await exchange("GET", "/length", 2);
        co_await exchange("POST", "/echo", 3, "SELECT 1");
        co_await exchange("GET", "/chunked", 3);
        co_await exchange("GET", "/empty", 16);
        co_await exchange("GET", "/large", 1000);
        co_await exchange("GET", "/close", 16);
        try {
            co_await client->Do(TRequest("GET", "/length", {{"Host", "localhost"}}));
        } catch (const std::logic_error&) {
            refused = true;
        }

        TSocket second(poller, address.Domain());
        co_await second.Connect(address);
        client = std::make_unique<THttpClient<TSocket>>(std::move(second));
        co_await exchange("GET", "/length", 16, {}, true);
    }(loop.Poller(), address, results, refused);
    Complete(loop, task);

    const std::vector<std::pair<std::string, bool>> expected = {
        {"hello", true}, {"SELECT 1", true}, {"Hello World", true}, {"", true}, {LargeBody(), true},
        {"bye", false}, {"hello", false}};
    ASSERT_EQ(results.size(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(results[i].Status, 200) << i;
        EXPECT_TRUE(results[i].Body == expected[i].first) << i;
        EXPECT_EQ(results[i].Reusable, expected[i].second) << i;
    }
    EXPECT_EQ(results[2].Trailers, (TFields{{"X-Rows", "2"}}));
    EXPECT_TRUE(refused);
}

// An endless chunked body is read as it arrives.
template<typename TPoller>
void test_http_client_endless() {
    using TSocket = typename TPoller::TSocket;
    TLoop<TPoller> loop;
    TClientTestRouter router(loop.Poller());
    TAddress address{"127.0.0.1", GetFreePort()};
    auto server = StartServer(loop.Poller(), address, router);

    std::string received;
    auto task = [](TPoller& poller, TAddress address, std::string& received) -> TFuture<void> {
        TSocket socket(poller, address.Domain());
        co_await socket.Connect(address);
        THttpClient<TSocket> client(std::move(socket));
        TResponse response = co_await client.Do(TRequest("GET", "/endless", {{"Host", "localhost"}}));
        char buffer[64];
        while (received.find("event 9\n") == std::string::npos) {
            ssize_t size = co_await response.ReadBodySome(buffer, sizeof(buffer));
            if (size == 0) {
                break;
            }
            received.append(buffer, size);
        }
    }(loop.Poller(), address, received);
    Complete(loop, task);

    std::string expected;
    for (int i = 0; i < 10; ++i) {
        expected += "event " + std::to_string(i) + "\n";
    }
    EXPECT_EQ(received.substr(0, expected.size()), expected);
    // The handler stops once its writes fail on the closed connection
    EXPECT_TRUE(StepUntil(loop, [&] { return router.Finished == router.Started; }));
}

// A chunked body that the server ends by closing the connection is an error.
template<typename TPoller>
void test_http_client_cut() {
    using TSocket = typename TPoller::TSocket;
    TLoop<TPoller> loop;
    TClientTestRouter router(loop.Poller());
    TAddress address{"127.0.0.1", GetFreePort()};
    auto server = StartServer(loop.Poller(), address, router);

    std::string body;
    std::string error;
    bool refused = false;
    auto task = [](TPoller& poller, TAddress address, std::string& body, std::string& error, bool& refused) -> TFuture<void> {
        TSocket socket(poller, address.Domain());
        co_await socket.Connect(address);
        THttpClient<TSocket> client(std::move(socket));
        TResponse response = co_await client.Do(TRequest("GET", "/cut", {{"Host", "localhost"}}));
        char buffer[64];
        try {
            while (ssize_t size = co_await response.ReadBodySome(buffer, sizeof(buffer))) {
                body.append(buffer, size);
            }
        } catch (const std::runtime_error& ex) {
            error = ex.what();
        }
        refused = co_await Refuses(client, &response);
    }(loop.Poller(), address, body, error, refused);
    Complete(loop, task);

    EXPECT_EQ(body, "partial");
    EXPECT_EQ(error, "Connection closed");
    EXPECT_TRUE(refused);
}

// Do() copies its request, so a temporary request may die while the write is pending.
template<typename TPoller>
void test_http_client_temporary_request() {
    using TSocket = typename TPoller::TSocket;
    TLoop<TPoller> loop;
    TClientTestRouter router(loop.Poller());
    TAddress address{"127.0.0.1", GetFreePort()};
    auto server = StartServer(loop.Poller(), address, router);

    // Larger than a socket buffer, so the write waits
    const std::string sent(16 << 20, 'r');
    std::string received;
    auto task = [](TPoller& poller, TAddress address, const std::string& sent, std::string& received) -> TFuture<void> {
        TSocket socket(poller, address.Domain());
        co_await socket.Connect(address);
        THttpClient<TSocket> client(std::move(socket));
        auto pending = client.Do(TRequest("POST", "/echo", {{"Host", "localhost"}, {"Connection", "close"}}, sent));
        TResponse response = co_await pending;
        std::vector<char> buffer(64 * 1024);
        while (ssize_t size = co_await response.ReadBodySome(buffer.data(), buffer.size())) {
            received.append(buffer.data(), size);
        }
    }(loop.Poller(), address, sent, received);
    Complete(loop, task);
    EXPECT_TRUE(received == sent);
    // The server ends the connection, so its handler does not outlive the test
    EXPECT_TRUE(StepUntil(loop, [&] { return router.Finished == router.Started; }));
}

// Do() and ReadBodySome() lose a race with a timer, as with a read timeout: they are destroyed
// while they wait, the connection is unusable, and the answer that comes later wakes nothing.
template<typename TPoller>
void test_http_client_abandon() {
    using TSocket = typename TPoller::TSocket;
    TLoop<TPoller> loop;
    TClientTestRouter router(loop.Poller());
    TAddress address{"127.0.0.1", GetFreePort()};
    auto server = StartServer(loop.Poller(), address, router);

    struct TOutcome {
        bool Completed = true;
        bool Refused = false;
    };
    TOutcome silent, upload, stall;
    auto task = [](TPoller& poller, TAddress address, TClientTestRouter& router,
        TOutcome& silent, TOutcome& upload, TOutcome& stall) -> TFuture<void>
    {
        auto connect = [&]() -> TFuture<std::unique_ptr<THttpClient<TSocket>>> {
            TSocket socket(poller, address.Domain());
            co_await socket.Connect(address);
            co_return std::make_unique<THttpClient<TSocket>>(std::move(socket));
        };
        // Waits for the head
        auto silentClient = co_await connect();
        silent.Completed = co_await BeatsTimer(poller,
            silentClient->Do(TRequest("GET", "/silent", {{"Host", "localhost"}})).Ignore());
        // Waits to write a body the server does not read, or for the head
        auto uploadClient = co_await connect();
        upload.Completed = co_await BeatsTimer(poller,
            uploadClient->Do(TRequest("POST", "/silent", {{"Host", "localhost"}}, std::string(16 << 20, 'u'))).Ignore());
        // Waits for the next chunk
        auto stallClient = co_await connect();
        TResponse stallResponse = co_await stallClient->Do(TRequest("GET", "/stall", {{"Host", "localhost"}}));
        char buffer[64];
        std::string first;
        while (first.size() < 5) {
            ssize_t size = co_await stallResponse.ReadBodySome(buffer, sizeof(buffer));
            if (size == 0) {
                break;
            }
            first.append(buffer, size);
        }
        stall.Completed = co_await BeatsTimer(poller, stallResponse.ReadBodySome(buffer, sizeof(buffer)).Ignore());

        // The answers come to sockets whose reads were destroyed
        router.Release = true;
        co_await poller.Sleep(std::chrono::milliseconds(50));
        silent.Refused = co_await Refuses(*silentClient);
        upload.Refused = co_await Refuses(*uploadClient);
        stall.Refused = co_await Refuses(*stallClient, &stallResponse);
    }(loop.Poller(), address, router, silent, upload, stall);
    Complete(loop, task);

    for (const auto* outcome : {&silent, &upload, &stall}) {
        EXPECT_FALSE(outcome->Completed);
        EXPECT_TRUE(outcome->Refused);
    }
    EXPECT_TRUE(StepUntil(loop, [&] { return router.Started == 3 && router.Finished == 3; }));
}

#define TEST_SUITE_NAME "test_http"

#define poller_test_1(f, poller) RegisterTest(#f, #poller, f<poller>)
#if defined(__linux__) && defined(HAVE_URING)
#define poller_test(f) poller_test_1(f, TSelect); poller_test_1(f, TPoll); poller_test_1(f, TEPoll); poller_test_1(f, TUring)
#elif defined(__linux__)
#define poller_test(f) poller_test_1(f, TSelect); poller_test_1(f, TPoll); poller_test_1(f, TEPoll)
#elif defined(__APPLE__) || defined(__FreeBSD__)
#define poller_test(f) poller_test_1(f, TSelect); poller_test_1(f, TPoll); poller_test_1(f, TKqueue)
#elif defined(_WIN32)
#define poller_test(f) poller_test_1(f, TSelect); poller_test_1(f, TPoll); poller_test_1(f, TEPoll); poller_test_1(f, TIOCp)
#else
#define poller_test(f) poller_test_1(f, TSelect); poller_test_1(f, TPoll)
#endif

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
    ADD_TEST(unit_test, test_http_server_limits);
    ADD_TEST(unit_test, test_http_client_request);
    ADD_TEST(unit_test, test_http_client_response);
    ADD_TEST(unit_test, test_http_client_split_reads);
    ADD_TEST(unit_test, test_http_client_size_parsing);
    ADD_TEST(unit_test, test_http_client_body_cut);
    ADD_TEST(unit_test, test_http_client_header_limit);
    ADD_TEST(unit_test, test_http_client_direct_read);
    ADD_TEST(unit_test, test_http_client_response_lifetime);
    ADD_TEST(unit_test, test_http_client_abandon_scripted);
    ADD_TEST(unit_test, test_http_field_values);
    poller_test(test_http_client_server);
    poller_test(test_http_client_endless);
    poller_test(test_http_client_temporary_request);
    poller_test(test_http_client_cut);
    poller_test(test_http_client_abandon);
    RegisterTest("test_http_server_wait_hang_up", "TSelect", test_http_server_wait_hang_up<TSelect>);
#if defined(__APPLE__) || defined(__FreeBSD__)
    RegisterTest("test_http_server_wait_hang_up", "TKqueue", test_http_server_wait_hang_up<TKqueue>);
#else
    RegisterTest("test_http_server_wait_hang_up", "TEPoll", test_http_server_wait_hang_up<TEPoll>);
#endif

    return RUN_ALL_TESTS();
}