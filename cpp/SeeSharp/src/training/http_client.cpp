#include "training/http_client.hpp"

#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>

#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace
{
struct Url
{
    std::string host;
    std::string port = "80";
    std::string path = "/";
};

bool parseUrl(const std::string& text, Url& url)
{
    static const std::string scheme = "http://";
    if (text.compare(0, scheme.size(), scheme) != 0)
        return false;
    for (unsigned char symbol : text)
        if (symbol <= 0x20 || symbol == 0x7f)
            return false;                // пробелы/CRLF: защита от подмены заголовков
    const size_t hostStart = scheme.size();
    const size_t pathStart = text.find('/', hostStart);
    std::string authority = text.substr(
        hostStart, pathStart == std::string::npos ? std::string::npos
                                                  : pathStart - hostStart);
    if (pathStart != std::string::npos)
        url.path = text.substr(pathStart);
    const size_t colon = authority.rfind(':');
    if (colon != std::string::npos)
    {
        url.port = authority.substr(colon + 1);
        authority.resize(colon);
    }
    url.host = authority;
    return !url.host.empty() && !url.port.empty();
}

bool sendAll(int socketFd, const char* data, size_t size)
{
    while (size > 0)
    {
        const ssize_t sent = send(socketFd, data, size, MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent <= 0)
            return false;
        data += sent;
        size -= static_cast<size_t>(sent);
    }
    return true;
}

int connectTo(const Url& url, int timeoutSeconds, std::string& error)
{
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* addresses = nullptr;
    const int resolved = getaddrinfo(url.host.c_str(), url.port.c_str(), &hints, &addresses);
    if (resolved != 0)
    {
        error = std::string("адрес не найден: ") + gai_strerror(resolved);
        return -1;
    }
    int socketFd = -1;
    for (addrinfo* address = addresses; address; address = address->ai_next)
    {
        socketFd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (socketFd < 0)
            continue;
        timeval timeout{};
        timeout.tv_sec = timeoutSeconds;
        setsockopt(socketFd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        setsockopt(socketFd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        if (connect(socketFd, address->ai_addr, address->ai_addrlen) == 0)
            break;
        error = std::string("нет соединения: ") + std::strerror(errno);
        close(socketFd);
        socketFd = -1;
    }
    freeaddrinfo(addresses);
    return socketFd;
}
} // namespace

HttpResult httpRequest(const HttpCall& call)
{
    HttpResult result;
    Url url;
    if (!parseUrl(call.url, url))
    {
        result.error = "адрес сервера должен иметь вид http://host:port";
        return result;
    }
    const int socketFd = connectTo(url, call.timeoutSeconds, result.error);
    if (socketFd < 0)
    {
        if (result.error.empty())
            result.error = "нет соединения с сервером";
        return result;
    }
    result.error.clear();

    const uint64_t length = call.streamBody ? call.streamLength : call.body.size();
    std::string head = call.method + " " + url.path + " HTTP/1.0\r\nHost: " + url.host +
                       "\r\nConnection: close\r\nContent-Length: " +
                       std::to_string(length) + "\r\n";
    for (const auto& header : call.headers)
        head += header.first + ": " + header.second + "\r\n";
    head += "\r\n";

    bool sent = sendAll(socketFd, head.data(), head.size());
    if (sent && call.streamBody)
        sent = call.streamBody([socketFd](const char* data, size_t size) {
            return sendAll(socketFd, data, size);
        });
    else if (sent)
        sent = sendAll(socketFd, call.body.data(), call.body.size());
    // Сервер мог ответить отказом, не дочитав тело, — ответ всё равно читаем

    std::ofstream file;
    std::string responseHead;
    bool headersDone = false;
    long long expected = -1;             // Content-Length ответа, если объявлен
    long long bodyBytes = 0;
    char buffer[16384];
    for (;;)
    {
        const ssize_t received = recv(socketFd, buffer, sizeof(buffer), 0);
        if (received < 0 && errno == EINTR)
            continue;
        if (received < 0)
        {
            result.error = std::string("ошибка чтения ответа: ") + std::strerror(errno);
            break;
        }
        if (received == 0)
            break;
        const char* data = buffer;
        size_t size = static_cast<size_t>(received);
        if (!headersDone)
        {
            responseHead.append(data, size);
            const size_t end = responseHead.find("\r\n\r\n");
            if (end == std::string::npos)
            {
                if (responseHead.size() > 65536)
                {
                    result.error = "некорректный ответ сервера";
                    break;
                }
                continue;
            }
            headersDone = true;
            const size_t space = responseHead.find(' ');
            if (space != std::string::npos)
                result.status = std::atoi(responseHead.c_str() + space + 1);
            const std::string rest = responseHead.substr(end + 4);
            responseHead.resize(end);
            std::string lowered = responseHead;
            for (char& symbol : lowered)
                symbol = static_cast<char>(std::tolower(static_cast<unsigned char>(symbol)));
            const size_t lengthAt = lowered.find("\r\ncontent-length:");
            if (lengthAt != std::string::npos)
                expected = std::atoll(lowered.c_str() + lengthAt + 17);
            bodyBytes = static_cast<long long>(rest.size());
            if (!call.saveTo.empty() && result.status >= 200 && result.status < 300)
            {
                file.open(call.saveTo, std::ios::binary | std::ios::trunc);
                if (!file)
                {
                    result.error = "не могу записать " + call.saveTo;
                    break;
                }
                file.write(rest.data(), static_cast<std::streamsize>(rest.size()));
            }
            else
                result.body = rest;
            continue;
        }
        bodyBytes += static_cast<long long>(size);
        if (file.is_open())
            file.write(data, static_cast<std::streamsize>(size));
        else if (result.body.size() < 4 * 1024 * 1024)
            result.body.append(data, size);
    }
    close(socketFd);

    if (file.is_open())
    {
        file.close();
        if (!file)
            result.error = "ошибка записи " + call.saveTo;
    }
    if (result.error.empty() && headersDone && expected >= 0 && bodyBytes < expected)
        result.error = "ответ сервера оборван";
    if (result.error.empty() && !headersDone)
        result.error = sent ? "сервер закрыл соединение без ответа"
                            : "не удалось отправить запрос";
    return result;
}
