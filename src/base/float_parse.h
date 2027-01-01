#pragma once
#include <cmath>
#include <charconv>
#include <string>
#include <cstdlib>
#include <cerrno>
#include <type_traits>
namespace azora {
// Zig 0.14's bundled libc++ omits floating point from_chars.
template<class T> std::from_chars_result readFloat(const char *first,const char *last,T& out,
                                                  std::chars_format fmt=std::chars_format::general) {
#ifdef _WIN32
    std::string text=fmt==std::chars_format::hex?"0x":"";
    auto prefix=text.size();
    text.append(first,last);
    char *end=nullptr;
    errno=0;
    auto value=std::is_same_v<T,float>?std::strtof(text.c_str(),&end):std::strtod(text.c_str(),&end);
    auto count=size_t(end-text.c_str());
    if(count<=prefix) return {first,std::errc::invalid_argument};
    auto next=first+(count-prefix);
    if(errno==ERANGE && (value==0 || value==HUGE_VAL || value==-HUGE_VAL)) return {next,std::errc::result_out_of_range};
    out=T(value);
    return {next,{}};
#else
    return std::from_chars(first,last,out,fmt);
#endif
}
}
