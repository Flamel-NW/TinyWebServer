#include "url_codec.h"

#include <algorithm>

using namespace std;

namespace {
int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
}

// 路径中的 + 是字面字符，只有表单的 + 表示空格。
bool url::decode(string_view raw, bool form, string& out, size_t limit) {
    out.clear();
    for (size_t i = 0; i < raw.size(); ++i) {
        unsigned char ch = raw[i];
        if (ch == '%') {
            if (i + 2 >= raw.size())
                return false;
            int high = hex_value(raw[i + 1]);
            int low = hex_value(raw[i + 2]);
            if (high < 0 || low < 0)
                return false;
            ch = static_cast<unsigned char>(high * 16 + low);
            i += 2;
        } else if (form && ch == '+') {
            ch = ' ';
        }
        if (ch < 0x20 || ch == 0x7f || out.size() == limit)
            return false;
        out.push_back(static_cast<char>(ch));
    }
    return true;
}

bool url::decode_credential(string_view raw, string& out) {
    // 一次分配，避免解码过程中扩容和复制密码。
    out.reserve(min<size_t>(raw.size(), 100));
    return !raw.empty() && decode(raw, true, out, 100);
}
