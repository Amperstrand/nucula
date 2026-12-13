#include "ndef_codec.hpp"
#include <cstring>

static void set_err(const char **err_out, const char *msg)
{
    if (err_out)
        *err_out = msg;
}

bool ndef_encode_https_uri(const char *url,
                           std::vector<uint8_t> &msg_out,
                           const char **err_out,
                           bool abbreviate)
{
    set_err(err_out, nullptr);

    if (!url || url[0] == '\0') {
        set_err(err_out, "URL is empty");
        return false;
    }

    static constexpr char kHttpsPrefix[] = "https://";
    static constexpr size_t kHttpsLen = sizeof(kHttpsPrefix) - 1;
    static constexpr char kHttpsWwwPrefix[] = "https://www.";
    static constexpr size_t kHttpsWwwLen = sizeof(kHttpsWwwPrefix) - 1;

    if (strncmp(url, kHttpsPrefix, kHttpsLen) != 0) {
        set_err(err_out, "only https:// URLs are allowed");
        return false;
    }

    const char *host = url + kHttpsLen;
    if (*host == '\0' || *host == '/' || *host == '?' || *host == '#' ||
        *host == ':' || *host == '@') {
        set_err(err_out, "URL is missing host");
        return false;
    }

    size_t url_len = 0;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(url); *p; ++p) {
        if (*p <= 0x20 || *p == 0x7F) {
            set_err(err_out, "URL contains whitespace or control characters");
            return false;
        }
        ++url_len;
    }

    uint8_t id_code = 0x00;
    const char *body = url;
    size_t body_len = url_len;

    if (abbreviate) {
        if (url_len > kHttpsWwwLen &&
            strncmp(url, kHttpsWwwPrefix, kHttpsWwwLen) == 0 &&
            url[kHttpsWwwLen] != '/' && url[kHttpsWwwLen] != '?' &&
            url[kHttpsWwwLen] != '#' && url[kHttpsWwwLen] != ':') {
            id_code = 0x02;
            body = url + kHttpsWwwLen;
            body_len = url_len - kHttpsWwwLen;
        } else {
            id_code = 0x04;
            body = url + kHttpsLen;
            body_len = url_len - kHttpsLen;
        }
    }

    if (body_len > NDEF_MAX_MESSAGE_SIZE - 1) {
        set_err(err_out, "URL exceeds 4094-byte NDEF message limit");
        return false;
    }

    const size_t payload_len = 1 + body_len;
    const bool short_record = (payload_len <= 255);
    const size_t header_len = short_record ? 4 : 7;
    if (payload_len > NDEF_MAX_MESSAGE_SIZE - header_len) {
        set_err(err_out, "URL exceeds 4094-byte NDEF message limit");
        return false;
    }

    const size_t record_len = header_len + payload_len;
    std::vector<uint8_t> out;
    out.reserve(record_len);

    if (short_record) {
        out.push_back(0xD1);
        out.push_back(0x01);
        out.push_back(static_cast<uint8_t>(payload_len));
    } else {
        out.push_back(0xC1);
        out.push_back(0x01);
        out.push_back(static_cast<uint8_t>((payload_len >> 24) & 0xFF));
        out.push_back(static_cast<uint8_t>((payload_len >> 16) & 0xFF));
        out.push_back(static_cast<uint8_t>((payload_len >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>(payload_len & 0xFF));
    }
    out.push_back(0x55);
    out.push_back(id_code);
    out.insert(out.end(),
               reinterpret_cast<const uint8_t *>(body),
               reinterpret_cast<const uint8_t *>(body) + body_len);

    msg_out = std::move(out);
    return true;
}

NdefValidation ndef_validate_message(const uint8_t *msg, size_t len)
{
    if (!msg || len == 0)
        return {false, 0, "empty NDEF message"};

    if (len > NDEF_MAX_MESSAGE_SIZE)
        return {false, 0, "NDEF message exceeds 4094-byte file limit"};

    size_t pos = 0;
    size_t record_count = 0;
    bool in_chunk = false;

    while (pos < len) {
        if (len - pos < 2)
            return {false, 0, "truncated record header"};

        const uint8_t flags = msg[pos];
        const uint8_t type_len = msg[pos + 1];

        const bool mb = (flags & 0x80) != 0;
        const bool me = (flags & 0x40) != 0;
        const bool cf = (flags & 0x20) != 0;
        const bool sr = (flags & 0x10) != 0;
        const bool il = (flags & 0x08) != 0;
        const uint8_t tnf = flags & 0x07;

        if (record_count == 0 && !mb)
            return {false, 0, "first record missing MB flag"};
        if (record_count > 0 && mb)
            return {false, 0, "MB flag set on non-first record"};
        if (tnf == 0x07)
            return {false, 0, "reserved TNF 0x07"};

        if (!in_chunk) {
            if (tnf == 0x06)
                return {false, 0, "TNF unchanged outside chunked record"};
            if (cf) {
                if (tnf == 0x00)
                    return {false, 0, "empty record cannot be chunked"};
                if (me)
                    return {false, 0, "chunked record cannot have ME flag"};
                in_chunk = true;
            }
        } else {
            if (tnf != 0x06)
                return {false, 0, "chunk continuation must use TNF unchanged"};
            if (type_len != 0 || il)
                return {false, 0, "chunk continuation must have no type or ID"};
            if (cf && me)
                return {false, 0, "chunked record cannot have ME flag"};
            if (!cf)
                in_chunk = false;
        }

        size_t cursor = pos + 2;
        uint32_t payload_len = 0;
        if (sr) {
            if (len - cursor < 1)
                return {false, 0, "truncated record header"};
            payload_len = msg[cursor++];
        } else {
            if (len - cursor < 4)
                return {false, 0, "truncated record header"};
            payload_len = (static_cast<uint32_t>(msg[cursor]) << 24) |
                          (static_cast<uint32_t>(msg[cursor + 1]) << 16) |
                          (static_cast<uint32_t>(msg[cursor + 2]) << 8) |
                          static_cast<uint32_t>(msg[cursor + 3]);
            cursor += 4;
        }

        uint8_t id_len = 0;
        if (il) {
            if (len - cursor < 1)
                return {false, 0, "truncated record header"};
            id_len = msg[cursor++];
        }

        if (tnf == 0x00) {
            if (type_len != 0 || il || payload_len != 0)
                return {false, 0, "empty record must have zero type, ID, and payload"};
        } else if (tnf == 0x05) {
            if (type_len != 0)
                return {false, 0, "unknown record must have zero type length"};
        } else if (tnf >= 0x01 && tnf <= 0x04) {
            if (type_len == 0)
                return {false, 0, "record missing type"};
        }

        size_t rem = len - cursor;
        if (type_len > rem)
            return {false, 0, "truncated record type"};
        rem -= type_len;
        if (id_len > rem)
            return {false, 0, "truncated record ID"};
        rem -= id_len;
        if (static_cast<size_t>(payload_len) > rem)
            return {false, 0, "truncated record payload"};

        pos = cursor + type_len + id_len + static_cast<size_t>(payload_len);
        ++record_count;

        if (me) {
            if (pos != len)
                return {false, 0, "trailing bytes after final record"};
            return {true, record_count, nullptr};
        }
        if (pos == len)
            return {false, 0, "missing ME flag on final record"};
    }

    return {false, 0, "missing ME flag on final record"};
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool ndef_decode_hex(const char *hex,
                     std::vector<uint8_t> &bytes_out,
                     const char **err_out,
                     size_t max_bytes)
{
    set_err(err_out, nullptr);

    if (!hex) {
        set_err(err_out, "empty hex input");
        return false;
    }

    std::vector<uint8_t> out;
    int hi = -1;

    for (const char *p = hex; *p; ++p) {
        char c = *p;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
            continue;
        int n = hex_nibble(c);
        if (n < 0) {
            set_err(err_out, "invalid hex character");
            return false;
        }
        if (hi < 0) {
            hi = n;
        } else {
            if (out.size() >= max_bytes) {
                set_err(err_out, "NDEF message exceeds 4094-byte file limit");
                return false;
            }
            out.push_back(static_cast<uint8_t>((hi << 4) | n));
            hi = -1;
        }
    }

    if (hi >= 0) {
        set_err(err_out, "odd number of hex digits");
        return false;
    }
    if (out.empty()) {
        set_err(err_out, "empty hex input");
        return false;
    }

    bytes_out = std::move(out);
    return true;
}
