#pragma once
// Проверка границ числовых параметров при разборе конфигурации. OpenCV на
// недопустимых значениях либо бросает исключение из потока обработки кадров,
// либо выходит за границы памяти (segmentation fault), поэтому значение
// отклоняется заранее: /apply возвращает понятную ошибку, а прежний детектор
// продолжает работать.

#include <cmath>
#include <sstream>
#include <stdexcept>
#include <string>

inline void requireRange(const char* name, double value, double minimum, double maximum)
{
    if (std::isfinite(value) && value >= minimum && value <= maximum)
        return;
    std::ostringstream message;
    message << name << " must be within " << minimum << ".." << maximum
            << " (got " << value << ")";
    throw std::invalid_argument(message.str());
}
