#pragma once
// Минимальный HTTP/1.0-клиент для связи с внешним сервером обучения
// (common/nn/train_server.py). Только http://, без TLS: рассчитан на
// локальную сеть стенда. Тело запроса может отдаваться потоком (tar датасета),
// тело ответа — писаться сразу в файл (скачивание модели).

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

struct HttpResult
{
    int status = 0;
    std::string body;
    std::string error;                   // сетевая ошибка; пусто = ответ получен

    bool ok() const { return error.empty() && status >= 200 && status < 300; }
};

struct HttpCall
{
    using ByteSink = std::function<bool(const char*, size_t)>;

    std::string method = "GET";
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    uint64_t streamLength = 0;                              // длина потокового тела
    std::function<bool(const ByteSink&)> streamBody;        // вместо body
    std::string saveTo;                                     // тело ответа -> файл
    int timeoutSeconds = 15;
};

HttpResult httpRequest(const HttpCall& call);
