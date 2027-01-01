#ifndef URL_CODEC_H
#define URL_CODEC_H

#include <string>
#include <string_view>

namespace url {
bool decode(std::string_view raw, bool form, std::string& out, size_t limit = std::string::npos);
// 旧网页字段和在线表单使用相同的解码及字节限制。
bool decode_credential(std::string_view raw, std::string& out);
}

#endif
