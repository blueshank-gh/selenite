#pragma once

#include <cerrno>
#include <cmath>
#include <cstdlib>

namespace selenite::sql_detail
{
    inline bool parse_decimal_double(const char* first, const char* last, double& out)
    {
        if (first == nullptr || last == nullptr || first == last)
        {
            return false;
        }
        const char* cursor = first;
        if (*cursor == '-')
        {
            ++cursor;
        }
        bool digits = false;
        while (cursor != last && *cursor >= '0' && *cursor <= '9')
        {
            digits = true;
            ++cursor;
        }
        if (cursor != last && *cursor == '.')
        {
            ++cursor;
            while (cursor != last && *cursor >= '0' && *cursor <= '9')
            {
                digits = true;
                ++cursor;
            }
        }
        if (!digits)
        {
            return false;
        }
        if (cursor != last && (*cursor == 'e' || *cursor == 'E'))
        {
            ++cursor;
            if (cursor != last && (*cursor == '+' || *cursor == '-'))
            {
                ++cursor;
            }
            bool exponent_digits = false;
            while (cursor != last && *cursor >= '0' && *cursor <= '9')
            {
                exponent_digits = true;
                ++cursor;
            }
            if (!exponent_digits)
            {
                return false;
            }
        }
        if (cursor != last)
        {
            return false;
        }
        errno = 0;
        char* end = nullptr;
        const double value = std::strtod(first, &end);
        if (end != last || !std::isfinite(value) || (value == 0.0 && errno == ERANGE))
        {
            return false;
        }
        out = value;
        return true;
    }
} // namespace selenite::sql_detail
