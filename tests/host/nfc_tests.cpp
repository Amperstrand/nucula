// Host tests for the firmware's NFC NDEF engine (main/ndef.cpp) — the
// code that actually runs on the devices. Two roles:
// - emulated tag (XIAO): APDU engine serving SELECT/READ/UPDATE
// - receiver: UPDATE BINARY chunk reassembly into a token callback

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "ndef.hpp"
#include "nci_proto.h"

void ndef_test_reset(void);

static int g_failed = 0;
static void expect(const char *name, bool ok)
{
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) g_failed++;
}

// APDU driver for the emulated tag.
struct Rsp {
    uint8_t buf[NDEF_MAX_DATA_SIZE + 8];
    size_t len = 0;
    uint16_t sw() const
    {
        return len >= 2 ? ((uint16_t)buf[len - 2] << 8) | buf[len - 1] : 0;
    }
    const uint8_t *data() const { return buf; }
    size_t data_len() const { return len >= 2 ? len - 2 : 0; }
};

static Rsp apdu(const uint8_t *a, size_t n)
{
    Rsp r;
    ndef_handle_apdu(a, n, r.buf, &r.len);
    return r;
}

static const uint8_t SEL_AID[] = {
    0x00, 0xA4, 0x04, 0x00, 0x07,
    0xD2, 0x76, 0x00, 0x00, 0x85, 0x01, 0x01, 0x00,
};
static const uint8_t SEL_HDR[] = {0x00, 0xA4, 0x00, 0x0C};
static const uint8_t READ_HDR[] = {0x00, 0xB0};
static const uint8_t UPD_HDR[] = {0x00, 0xD6};

static Rsp sel_file(uint16_t fid)
{
    uint8_t a[7] = {SEL_HDR[0], SEL_HDR[1], SEL_HDR[2], SEL_HDR[3], 0x02,
                    (uint8_t)(fid >> 8), (uint8_t)fid};
    return apdu(a, sizeof(a));
}

static Rsp read_bin(uint16_t off, uint8_t le)
{
    uint8_t a[5] = {READ_HDR[0], READ_HDR[1], (uint8_t)(off >> 8),
                    (uint8_t)off, le};
    return apdu(a, sizeof(a));
}

// Received-message capture for the UPDATE flow.
static std::vector<std::vector<uint8_t>> g_received;
static void on_message(const uint8_t *data, size_t len)
{
    g_received.emplace_back(data, data + len);
}

int main()
{
    // ------------------------------------------------------------------
    // Emulated tag: serve a message through the full Type 4 read flow.
    // ------------------------------------------------------------------
    ndef_test_reset();
    ndef_set_message("hello over tag");

    expect("SELECT AID -> 9000", apdu(SEL_AID, sizeof(SEL_AID)).sw() == 0x9000);
    expect("SELECT CC -> 9000", sel_file(0xE103).sw() == 0x9000);
    Rsp cc = read_bin(0, 15);
    expect("READ CC -> 15B + 9000", cc.sw() == 0x9000 && cc.data_len() == 15);
    // v2.0 mapping CC: CCLEN(2) version(1) MLe(2) MLc(2) then the NDEF
    // File Control TLV carrying E104.
    expect("CC: CCLEN 15, version 2.0, E104 control TLV",
           cc.data_len() >= 10 &&
           cc.data()[0] == 0x00 && cc.data()[1] == 0x0F &&
           cc.data()[2] == 0x20 &&
           cc.data()[7] == 0x04 && cc.data()[8] == 0x06 &&
           cc.data()[9] == 0xE1 && cc.data()[10] == 0x04);

    expect("SELECT NDEF (loaded) -> 9000", sel_file(0xE104).sw() == 0x9000);
    Rsp nlen = read_bin(0, 2);
    uint16_t n = nlen.data_len() == 2 ? ((uint16_t)nlen.data()[0] << 8) | nlen.data()[1] : 0;
    expect("READ NLEN sane", nlen.sw() == 0x9000 && n > 0 && n < NDEF_MAX_DATA_SIZE);

    Rsp file_head = read_bin(0, (uint8_t)(n + 2));
    std::string text;
    expect("served file parses back (NLEN form)",
           file_head.sw() == 0x9000 && file_head.data_len() == n + 2 &&
           ndef_parse_message(file_head.data(), file_head.data_len(), text) &&
           text == "hello over tag");

    // Out-of-bounds read rejected.
    expect("READ beyond file -> 6A82", read_bin(0, 250).sw() == 0x6A82 ||
          // (CC is 15 bytes; 250 must fail — but with NDEF selected 250
          // may fit; force CC selection where 250 > 15.)
          (sel_file(0xE103), read_bin(0, 250).sw() == 0x6A82));

    // ------------------------------------------------------------------
    // Protocol errors.
    // ------------------------------------------------------------------
    ndef_test_reset(); // no message loaded
    apdu(SEL_AID, sizeof(SEL_AID));
    expect("SELECT NDEF unloaded -> 6A82", sel_file(0xE104).sw() == 0x6A82);
    expect("SELECT unknown file -> 6A82", sel_file(0xE105).sw() == 0x6A82);
    uint8_t upd_cc[] = {0x00, 0xD6, 0x00, 0x00, 1, 0xAA};
    sel_file(0xE103);
    expect("UPDATE CC forbidden -> 6A82", apdu(upd_cc, sizeof(upd_cc)).sw() == 0x6A82);
    uint8_t upd_nofile[] = {0x00, 0xD6, 0x00, 0x00, 1, 0xAA};
    sel_file(0xE105); // rejected select leaves SEL_NONE
    expect("UPDATE no file -> 6A82", apdu(upd_nofile, sizeof(upd_nofile)).sw() == 0x6A82);
    uint8_t garbage[] = {0x80, 0xE0, 0x00, 0x00};
    expect("unknown APDU -> 6A82", apdu(garbage, sizeof(garbage)).sw() == 0x6A82);

    // ------------------------------------------------------------------
    // Receiver: UPDATE BINARY reassembly fires the callback exactly once.
    // ------------------------------------------------------------------
    ndef_test_reset();
    g_received.clear();
    ndef_set_receive_callback(on_message);
    apdu(SEL_AID, sizeof(SEL_AID));
    sel_file(0xE104); // file select ok even unloaded? no: 6A82, and
                      // SEL stays NONE — the phone flow requires a
                      // loaded message; exercise the real path instead:
    ndef_set_message("placeholder");
    sel_file(0xE104);

    // Build a small NDEF text file and write it NLEN-first in chunks.
    const std::string token = "cashuBrelayPayload123";
    size_t payload = 3 + token.size(); // status + "en" + text
    std::vector<uint8_t> rec = {0xD1, 0x01, (uint8_t)payload, 0x54, 0x02, 'e', 'n'};
    rec.insert(rec.end(), token.begin(), token.end());
    std::vector<uint8_t> file = {(uint8_t)(rec.size() >> 8), (uint8_t)rec.size()};
    file.insert(file.end(), rec.begin(), rec.end());

    // Chunk 1: NLEN + first body bytes (single write completes it).
    uint8_t w1[NDEF_MAX_DATA_SIZE + 8] = {UPD_HDR[0], UPD_HDR[1], 0x00, 0x00,
                                          (uint8_t)file.size()};
    memcpy(&w1[5], file.data(), file.size());
    Rsp r1 = apdu(w1, 5 + file.size());
    expect("single-write UPDATE -> 9000 + callback", r1.sw() == 0x9000 && g_received.size() == 1);
    if (!g_received.empty()) {
        auto &m = g_received[0];
        expect("callback bytes = NLEN + record",
               m.size() == file.size() && memcmp(m.data(), file.data(), m.size()) == 0);
        std::string text2;
        expect("re-assembled message parses to the token",
               ndef_parse_message(m.data(), m.size(), text2) && text2 == token);
        expect("token extracted from re-assembly",
               ndef_extract_cashu_token(text2) == "cashuBrelayPayload123");
    }

    // Multi-chunk, phone pattern: NLEN=0 init, body chunks from
    // offset 2, then the final NLEN write completes.
    ndef_test_reset();
    g_received.clear();
    ndef_set_receive_callback(on_message);
    ndef_set_message("placeholder2");
    apdu(SEL_AID, sizeof(SEL_AID));
    sel_file(0xE104);
    uint8_t init[] = {UPD_HDR[0], UPD_HDR[1], 0x00, 0x00, 2, 0x00, 0x00};
    apdu(init, sizeof(init)); // NLEN = 0: body follows
    expect("NLEN=0 init does not complete", g_received.empty());
    size_t body = file.size() - 2;
    uint8_t c1[NDEF_MAX_DATA_SIZE] = {UPD_HDR[0], UPD_HDR[1], 0x00, 0x02,
                                      (uint8_t)body};
    memcpy(&c1[5], file.data() + 2, body);
    apdu(c1, 5 + body); // whole body; NLEN still 0 -> not complete
    expect("body write with NLEN=0 does not complete", g_received.empty());
    uint8_t fin[] = {UPD_HDR[0], UPD_HDR[1], 0x00, 0x00, 2,
                     file[0], file[1]};
    apdu(fin, sizeof(fin)); // final NLEN -> fires
    expect("final NLEN write completes -> callback", g_received.size() == 1);

    // Truncated UPDATE rejected without state damage.
    ndef_test_reset();
    g_received.clear();
    ndef_set_receive_callback(on_message);
    ndef_set_message("placeholder3");
    apdu(SEL_AID, sizeof(SEL_AID));
    sel_file(0xE104);
    uint8_t trunc[] = {0x00, 0xD6, 0x00, 0x00, 8, 0x01}; // lc=8, only 1 byte
    expect("truncated UPDATE -> 6A82", apdu(trunc, sizeof(trunc)).sw() == 0x6A82);

    // ------------------------------------------------------------------
    // Token extraction strategies (the device twin of the rig tests).
    // ------------------------------------------------------------------
    expect("extract: bare cashuA",
           ndef_extract_cashu_token("cashuAUt4st") == "cashuAUt4st");
    expect("extract: #token= cashuB",
           ndef_extract_cashu_token("https://x.example/#token=cashuBAbC") == "cashuBAbC");
    expect("extract: ?token= cashuA",
           ndef_extract_cashu_token("https://x.example/?token=cashuAAq1") == "cashuAAq1");
    expect("extract: embedded cashuB",
           ndef_extract_cashu_token("junk cashuBZz9 trailing") == "cashuBZz9");
    expect("extract: none", ndef_extract_cashu_token("no tokens here").empty());

    // Long-record parse: >255 payload (SR cleared, 4-byte length),
    // NLEN-prefixed file form.
    std::string big(300, 'y');
    {
        std::vector<uint8_t> p2 = {0x02, 'e', 'n'};
        p2.insert(p2.end(), big.begin(), big.end());
        std::vector<uint8_t> long_rec = {0xC1, 0x01}; // MB|ME, SR=0, TNF=1
        uint32_t pl = (uint32_t)p2.size();
        long_rec.push_back((pl >> 24) & 0xFF);
        long_rec.push_back((pl >> 16) & 0xFF);
        long_rec.push_back((pl >> 8) & 0xFF);
        long_rec.push_back(pl & 0xFF);
        long_rec.push_back(0x54);
        long_rec.insert(long_rec.end(), p2.begin(), p2.end());
        std::vector<uint8_t> file3 = {(uint8_t)(long_rec.size() >> 8),
                                      (uint8_t)long_rec.size()};
        file3.insert(file3.end(), long_rec.begin(), long_rec.end());
        std::string text3;
        expect("long-record parse (300-char payload)",
               ndef_parse_message(file3.data(), file3.size(), text3) && text3 == big);
    }

    // ------------------------------------------------------------------
    // URI record encoding (pure codec: with/without abbreviation, limits,
    // non-https rejection).
    // ------------------------------------------------------------------
    {
        std::vector<uint8_t> msg;
        const char *err = nullptr;

        // With prefix abbreviation: https:// (0x04)
        const std::string url1 = "https://example.com/pay?a=1";
        bool ok = ndef_encode_https_uri(url1.c_str(), msg, &err, true);
        expect("URI encode https:// abbreviated ok",
               ok && err == nullptr && msg.size() == 4 + 1 + (url1.size() - 8) &&
               msg[0] == 0xD1 && msg[1] == 0x01 && msg[2] == (uint8_t)(1 + url1.size() - 8) &&
               msg[3] == 0x55 && msg[4] == 0x04);
        NdefValidation v1 = ndef_validate_message(msg.data(), msg.size());
        expect("URI https:// abbreviated passes validator", v1.ok && v1.record_count == 1);
        std::vector<uint8_t> f1 = {(uint8_t)(msg.size() >> 8), (uint8_t)msg.size()};
        f1.insert(f1.end(), msg.begin(), msg.end());
        std::string parsed1;
        expect("URI https:// abbreviated round-trips through parser",
               ndef_parse_message(f1.data(), f1.size(), parsed1) && parsed1 == url1);

        // With prefix abbreviation: https://www. (0x02)
        const std::string url2 = "https://www.example.com/bolt";
        ok = ndef_encode_https_uri(url2.c_str(), msg, &err, true);
        expect("URI encode https://www. uses code 0x02",
               ok && msg.size() == 4 + 1 + (url2.size() - 12) &&
               msg[0] == 0xD1 && msg[3] == 0x55 && msg[4] == 0x02);
        std::vector<uint8_t> f2 = {(uint8_t)(msg.size() >> 8), (uint8_t)msg.size()};
        f2.insert(f2.end(), msg.begin(), msg.end());
        std::string parsed2;
        expect("URI https://www. abbreviated round-trips",
               ndef_parse_message(f2.data(), f2.size(), parsed2) && parsed2 == url2);

        // Fallback from https://www./path to 0x04 so suffix is valid
        const std::string url_www_slash = "https://www./path";
        ok = ndef_encode_https_uri(url_www_slash.c_str(), msg, &err, true);
        expect("URI https://www./path falls back to 0x04",
               ok && msg[4] == 0x04);
        std::vector<uint8_t> f_ws = {(uint8_t)(msg.size() >> 8), (uint8_t)msg.size()};
        f_ws.insert(f_ws.end(), msg.begin(), msg.end());
        std::string parsed_ws;
        expect("URI https://www./path round-trips",
               ndef_parse_message(f_ws.data(), f_ws.size(), parsed_ws) && parsed_ws == url_www_slash);

        // Without prefix abbreviation: id_code 0x00
        ok = ndef_encode_https_uri(url2.c_str(), msg, &err, false);
        expect("URI encode without abbreviation uses code 0x00",
               ok && msg.size() == 4 + 1 + url2.size() &&
               msg[0] == 0xD1 && msg[3] == 0x55 && msg[4] == 0x00 &&
               memcmp(msg.data() + 5, url2.data(), url2.size()) == 0);
        NdefValidation v_noabbr = ndef_validate_message(msg.data(), msg.size());
        expect("URI without abbreviation passes validator", v_noabbr.ok && v_noabbr.record_count == 1);
        std::vector<uint8_t> f_noabbr = {(uint8_t)(msg.size() >> 8), (uint8_t)msg.size()};
        f_noabbr.insert(f_noabbr.end(), msg.begin(), msg.end());
        std::string parsed_noabbr;
        expect("URI without abbreviation round-trips",
               ndef_parse_message(f_noabbr.data(), f_noabbr.size(), parsed_noabbr) &&
               parsed_noabbr == url2);

        // Short-record max boundary (payload_len == 255 -> body_len == 254 -> SR=1)
        std::string sr_max_url = "https://example.com/" + std::string(254 - 12, 'a');
        ok = ndef_encode_https_uri(sr_max_url.c_str(), msg, &err, true);
        expect("URI SR=1 max boundary (payload 255)",
               ok && msg[0] == 0xD1 && msg[2] == 255 && msg.size() == 259);

        // Long-record min boundary (payload_len == 256 -> body_len == 255 -> SR=0)
        std::string lr_min_url = "https://example.com/" + std::string(255 - 12, 'b');
        ok = ndef_encode_https_uri(lr_min_url.c_str(), msg, &err, true);
        expect("URI SR=0 min boundary (payload 256)",
               ok && msg[0] == 0xC1 && msg[2] == 0 && msg[3] == 0 &&
               msg[4] == 0x01 && msg[5] == 0x00 && msg[6] == 0x55 && msg.size() == 263);
        expect("URI SR=0 passes validator",
               ndef_validate_message(msg.data(), msg.size()).ok);

        // Exact max NDEF message size (4094 bytes: 7 header + 1 id + 4086 suffix)
        std::string max_url = "https://example.com/" + std::string(4086 - 12, 'x');
        ok = ndef_encode_https_uri(max_url.c_str(), msg, &err, true);
        expect("URI exact 4094-byte file limit accepted",
               ok && msg.size() == NDEF_MAX_MESSAGE_SIZE &&
               ndef_validate_message(msg.data(), msg.size()).ok);

        // Same URL without abbreviation exceeds 4094 bytes -> refused
        std::vector<uint8_t> kept = {0xAA, 0xBB};
        ok = ndef_encode_https_uri(max_url.c_str(), kept, &err, false);
        expect("URI without abbreviation over 4094-byte limit refused",
               !ok && err != nullptr && kept.size() == 2 && kept[0] == 0xAA);

        // 1 byte over 4094-byte limit with abbreviation -> refused
        std::string over_url = max_url + "z";
        ok = ndef_encode_https_uri(over_url.c_str(), kept, &err, true);
        expect("URI 1 byte over limit refused", !ok && err != nullptr);

        // Non-https and malformed URLs refused
        const char *bad_urls[] = {
            nullptr,
            "",
            "http://example.com/pay",
            "ftp://example.com/file",
            "javascript:alert(1)",
            "lnurlw://example.com/cb",
            "example.com/no-scheme",
            "HTTPS://example.com/upper",
            "https://",
            "https:///no-host",
            "https://?no-host",
            "https://example.com/has space",
            "https://example.com/tab\there",
            "https://example.com/nl\nhere",
        };
        bool all_bad_refused = true;
        for (const char *u : bad_urls) {
            const char *e = nullptr;
            if (ndef_encode_https_uri(u, kept, &e, true) || e == nullptr)
                all_bad_refused = false;
            if (ndef_encode_https_uri(u, kept, &e, false) || e == nullptr)
                all_bad_refused = false;
        }
        expect("non-https and malformed URLs refused (abbr and non-abbr)", all_bad_refused);
    }

    // ------------------------------------------------------------------
    // Raw NDEF message validator (good, truncated, over-long, missing ME,
    // multi-record, chunking, TNF rules).
    // ------------------------------------------------------------------
    {
        // Good: 2-record message (URI + Android Application Record)
        std::vector<uint8_t> two_rec = {
            0x91, 0x01, 0x0C, 0x55, 0x04,
            'e', 'x', 'a', 'm', 'p', 'l', 'e', '.', 'c', 'o', 'm',
            0x54, 0x0F, 0x0B,
            'a', 'n', 'd', 'r', 'o', 'i', 'd', '.', 'c', 'o', 'm', ':', 'p', 'k', 'g',
            'c', 'o', 'm', '.', 'e', 'x', 'a', 'm', 'p', 'l', 'e'
        };
        NdefValidation v = ndef_validate_message(two_rec.data(), two_rec.size());
        expect("validator: good 2-record URI+AAR", v.ok && v.record_count == 2);

        // Good: 3-record message (MB, middle, ME)
        std::vector<uint8_t> three_rec = {
            0x91, 0x01, 0x02, 0x55, 0x04, 'a',
            0x11, 0x01, 0x02, 0x55, 0x04, 'b',
            0x51, 0x01, 0x02, 0x55, 0x04, 'c',
        };
        v = ndef_validate_message(three_rec.data(), three_rec.size());
        expect("validator: good 3-record message", v.ok && v.record_count == 3);

        // Good: record with IL=1 (ID field present)
        std::vector<uint8_t> with_id = {0xD9, 0x01, 0x02, 0x02, 0x55, 'i', 'd', 0x04, 'a'};
        v = ndef_validate_message(with_id.data(), with_id.size());
        expect("validator: good record with ID (IL=1)", v.ok && v.record_count == 1);

        // Good: empty NDEF record (TNF=0)
        std::vector<uint8_t> empty_rec = {0xD0, 0x00, 0x00};
        v = ndef_validate_message(empty_rec.data(), empty_rec.size());
        expect("validator: good empty record (TNF=0)", v.ok && v.record_count == 1);

        // Good: unknown record (TNF=5)
        std::vector<uint8_t> unk_rec = {0xD5, 0x00, 0x02, 0xDE, 0xAD};
        v = ndef_validate_message(unk_rec.data(), unk_rec.size());
        expect("validator: good unknown record (TNF=5)", v.ok && v.record_count == 1);

        // Good: valid 2-chunk record
        std::vector<uint8_t> chunked = {
            0xB1, 0x01, 0x02, 0x55, 0x04, 'a',
            0x56, 0x00, 0x02, 'b', 'c',
        };
        v = ndef_validate_message(chunked.data(), chunked.size());
        expect("validator: good chunked record", v.ok && v.record_count == 2);

        // Good: exact max 4094-byte raw message
        std::vector<uint8_t> exact_max = {0xC1, 0x01, 0x00, 0x00, 0x0F, 0xF7, 0x55};
        exact_max.resize(NDEF_MAX_MESSAGE_SIZE, 'q');
        v = ndef_validate_message(exact_max.data(), exact_max.size());
        expect("validator: exact 4094-byte message ok", v.ok && v.record_count == 1);

        // Bad: empty
        expect("validator: empty refused",
               !ndef_validate_message(nullptr, 0).ok &&
               !ndef_validate_message(empty_rec.data(), 0).ok);

        // Bad: over-long (4095 bytes)
        std::vector<uint8_t> over_max = {0xC1, 0x01, 0x00, 0x00, 0x0F, 0xF8, 0x55};
        over_max.resize(NDEF_MAX_MESSAGE_SIZE + 1, 'q');
        v = ndef_validate_message(over_max.data(), over_max.size());
        expect("validator: over-long (4095 bytes) refused", !v.ok && v.error != nullptr);

        // Bad: missing ME on single record
        std::vector<uint8_t> no_me = {0x91, 0x01, 0x02, 0x55, 0x04, 'a'};
        v = ndef_validate_message(no_me.data(), no_me.size());
        expect("validator: missing ME on single record refused", !v.ok && v.error != nullptr);

        // Bad: missing ME on final record of 2-record message
        std::vector<uint8_t> no_me_2 = {
            0x91, 0x01, 0x02, 0x55, 0x04, 'a',
            0x11, 0x01, 0x02, 0x55, 0x04, 'b',
        };
        v = ndef_validate_message(no_me_2.data(), no_me_2.size());
        expect("validator: missing ME on final record refused", !v.ok && v.error != nullptr);

        // Bad: missing MB on first record
        std::vector<uint8_t> no_mb = {0x51, 0x01, 0x02, 0x55, 0x04, 'a'};
        expect("validator: missing MB refused", !ndef_validate_message(no_mb.data(), no_mb.size()).ok);

        // Bad: MB set on second record
        std::vector<uint8_t> dup_mb = {
            0x91, 0x01, 0x02, 0x55, 0x04, 'a',
            0xD1, 0x01, 0x02, 0x55, 0x04, 'b',
        };
        expect("validator: duplicate MB refused", !ndef_validate_message(dup_mb.data(), dup_mb.size()).ok);

        // Bad: truncated header / type / ID / payload
        std::vector<uint8_t> trunc_1 = {0xD1};
        std::vector<uint8_t> trunc_2 = {0xD1, 0x01};
        std::vector<uint8_t> trunc_lr = {0xC1, 0x01, 0x00, 0x00};
        std::vector<uint8_t> trunc_il = {0xD9, 0x01, 0x02};
        std::vector<uint8_t> trunc_type = {0xD1, 0x04, 0x01, 'a', 'b'};
        std::vector<uint8_t> trunc_id = {0xD9, 0x01, 0x01, 0x04, 0x55, 'i', 'd'};
        std::vector<uint8_t> trunc_pay = {0xD1, 0x01, 0x10, 0x55, 0x04, 'a', 'b'};
        expect("validator: truncated records refused",
               !ndef_validate_message(trunc_1.data(), trunc_1.size()).ok &&
               !ndef_validate_message(trunc_2.data(), trunc_2.size()).ok &&
               !ndef_validate_message(trunc_lr.data(), trunc_lr.size()).ok &&
               !ndef_validate_message(trunc_il.data(), trunc_il.size()).ok &&
               !ndef_validate_message(trunc_type.data(), trunc_type.size()).ok &&
               !ndef_validate_message(trunc_id.data(), trunc_id.size()).ok &&
               !ndef_validate_message(trunc_pay.data(), trunc_pay.size()).ok);

        // Bad: trailing bytes after ME=1
        std::vector<uint8_t> trailing = {0xD1, 0x01, 0x02, 0x55, 0x04, 'a', 0x00};
        expect("validator: trailing bytes after ME refused",
               !ndef_validate_message(trailing.data(), trailing.size()).ok);

        // Bad: reserved TNF=7, TNF=6 outside chunk, chunk with ME, empty with payload
        std::vector<uint8_t> tnf7 = {0xD7, 0x01, 0x01, 0x55, 0x00};
        std::vector<uint8_t> tnf6_alone = {0xD6, 0x00, 0x01, 0x00};
        std::vector<uint8_t> chunk_me = {0xF1, 0x01, 0x02, 0x55, 0x04, 'a'};
        std::vector<uint8_t> bad_empty = {0xD0, 0x00, 0x01, 0x00};
        std::vector<uint8_t> wk_notype = {0xD1, 0x00, 0x01, 0x00};
        expect("validator: invalid TNF/chunk/empty flags refused",
               !ndef_validate_message(tnf7.data(), tnf7.size()).ok &&
               !ndef_validate_message(tnf6_alone.data(), tnf6_alone.size()).ok &&
               !ndef_validate_message(chunk_me.data(), chunk_me.size()).ok &&
               !ndef_validate_message(bad_empty.data(), bad_empty.size()).ok &&
               !ndef_validate_message(wk_notype.data(), wk_notype.size()).ok);
    }

    // ------------------------------------------------------------------
    // Hex decoder for `nfc ndef <hex>`.
    // ------------------------------------------------------------------
    {
        std::vector<uint8_t> out;
        const char *err = nullptr;
        expect("hex decode compact",
               ndef_decode_hex("d10102550461", out, &err) &&
               out == std::vector<uint8_t>({0xD1, 0x01, 0x02, 0x55, 0x04, 0x61}));
        expect("hex decode with whitespace and mixed case",
               ndef_decode_hex("  D1 01\t02\n55 04 61  ", out, &err) &&
               out == std::vector<uint8_t>({0xD1, 0x01, 0x02, 0x55, 0x04, 0x61}));
        std::vector<uint8_t> kept = {0x42};
        expect("hex decode rejects empty", !ndef_decode_hex("   ", kept, &err) && kept.size() == 1);
        expect("hex decode rejects odd digits", !ndef_decode_hex("D10", kept, &err) && kept.size() == 1);
        expect("hex decode rejects non-hex", !ndef_decode_hex("D1 ZZ", kept, &err) && kept.size() == 1);
        std::string huge_hex((NDEF_MAX_MESSAGE_SIZE + 1) * 2, 'a');
        expect("hex decode rejects over-long (>4094 bytes)",
               !ndef_decode_hex(huge_hex.c_str(), kept, &err) && err != nullptr);
    }

    // ------------------------------------------------------------------
    // Emulated tag APDU serving of URI + raw NDEF, MLe=59 chunked reads,
    // and keeping previous message on rejected updates.
    // ------------------------------------------------------------------
    {
        ndef_test_reset();
        const char *err = nullptr;
        size_t ndef_bytes = 0;
        const std::string target = "https://example.com/boltcard?p=0123456789ABCDEF&c=FEDCBA9876543210";
        expect("ndef_set_uri succeeds", ndef_set_uri(target.c_str(), &err, &ndef_bytes) && ndef_bytes > 0);

        // Rejected URI and rejected raw NDEF MUST keep previous message intact.
        expect("rejected URI keeps previous message",
               !ndef_set_uri("http://insecure.example/x", &err) && err != nullptr);
        uint8_t bad_raw[] = {0x91, 0x01, 0x02, 0x55, 0x04, 'a'}; // missing ME
        expect("rejected raw NDEF keeps previous message",
               !ndef_set_raw_message(bad_raw, sizeof(bad_raw), &err) && err != nullptr);

        // Read back through Type 4 APDUs using MLe=59 chunks.
        expect("SELECT AID -> 9000", apdu(SEL_AID, sizeof(SEL_AID)).sw() == 0x9000);
        expect("SELECT NDEF -> 9000", sel_file(0xE104).sw() == 0x9000);
        Rsp nlen_rsp = read_bin(0, 2);
        uint16_t nlen_val = nlen_rsp.data_len() == 2
            ? ((uint16_t)nlen_rsp.data()[0] << 8) | nlen_rsp.data()[1] : 0;
        expect("READ NLEN matches encoded URI length",
               nlen_rsp.sw() == 0x9000 && nlen_val == ndef_bytes);

        std::vector<uint8_t> read_file = {nlen_rsp.data()[0], nlen_rsp.data()[1]};
        uint16_t off = 2;
        bool chunks_ok = true;
        while (off < nlen_val + 2) {
            uint8_t le = (uint8_t)((nlen_val + 2 - off) < 59 ? (nlen_val + 2 - off) : 59);
            Rsp c = read_bin(off, le);
            if (c.sw() != 0x9000 || c.data_len() != le) { chunks_ok = false; break; }
            read_file.insert(read_file.end(), c.data(), c.data() + c.data_len());
            off += le;
        }
        std::string decoded_uri;
        expect("chunked MLe=59 READ BINARY preserves and parses URI",
               chunks_ok && ndef_parse_message(read_file.data(), read_file.size(), decoded_uri) &&
               decoded_uri == target);

        // Long URI (> 300 bytes) read in MLe=59 chunks.
        std::string long_url = "https://www.example.com/long/" + std::string(320, 'k');
        expect("long URI ndef_set_uri succeeds", ndef_set_uri(long_url.c_str(), &err, &ndef_bytes));
        expect("SELECT NDEF (long URI) -> 9000", sel_file(0xE104).sw() == 0x9000);
        Rsp ln = read_bin(0, 2);
        uint16_t lval = ((uint16_t)ln.data()[0] << 8) | ln.data()[1];
        std::vector<uint8_t> lfile = {ln.data()[0], ln.data()[1]};
        uint16_t loff = 2;
        bool lchunks_ok = true;
        while (loff < lval + 2) {
            uint8_t le = (uint8_t)((lval + 2 - loff) < 59 ? (lval + 2 - loff) : 59);
            Rsp c = read_bin(loff, le);
            if (c.sw() != 0x9000 || c.data_len() != le) { lchunks_ok = false; break; }
            lfile.insert(lfile.end(), c.data(), c.data() + c.data_len());
            loff += le;
        }
        std::string decoded_long;
        expect("long URI MLe=59 chunked read parses back verbatim",
               lchunks_ok && ndef_parse_message(lfile.data(), lfile.size(), decoded_long) &&
               decoded_long == long_url);

        // Raw 2-record NDEF message served verbatim after 2-byte NLEN.
        std::vector<uint8_t> raw_two = {
            0x91, 0x01, 0x0C, 0x55, 0x04,
            'e', 'x', 'a', 'm', 'p', 'l', 'e', '.', 'c', 'o', 'm',
            0x51, 0x01, 0x05, 0x54, 0x02, 'e', 'n', 'o', 'k'
        };
        size_t rcnt = 0;
        expect("ndef_set_raw_message accepts 2-record message",
               ndef_set_raw_message(raw_two.data(), raw_two.size(), &err, &rcnt) && rcnt == 2);
        expect("SELECT NDEF (raw) -> 9000", sel_file(0xE104).sw() == 0x9000);
        Rsp rf = read_bin(0, (uint8_t)(raw_two.size() + 2));
        expect("READ BINARY serves exact NLEN + raw NDEF bytes",
               rf.sw() == 0x9000 && rf.data_len() == raw_two.size() + 2 &&
               rf.data()[0] == 0x00 && rf.data()[1] == raw_two.size() &&
               memcmp(rf.data() + 2, raw_two.data(), raw_two.size()) == 0);

        // Clear restores 6A82 on SELECT NDEF.
        ndef_clear_message();
        expect("SELECT NDEF after clear -> 6A82", sel_file(0xE104).sw() == 0x6A82);
    }

    // Regression: ndef_set_message (used by `nfc request`) produces exact Text "en" bytes.
    {
        ndef_test_reset();
        const char *creq = "creqAtest123";
        expect("ndef_set_message exact Text 'en' bytes", ndef_set_message(creq));
        apdu(SEL_AID, sizeof(SEL_AID));
        sel_file(0xE104);
        Rsp rf = read_bin(0, 2 + 4 + 3 + (uint8_t)strlen(creq));
        const uint8_t expected_hdr[] = {0x00, 0x13, 0xD1, 0x01, 0x0F, 0x54, 0x02, 'e', 'n'};
        expect("nfc request Text record header+payload byte-for-byte unchanged",
               rf.sw() == 0x9000 && rf.data_len() == sizeof(expected_hdr) + strlen(creq) &&
               memcmp(rf.data(), expected_hdr, sizeof(expected_hdr)) == 0 &&
               memcmp(rf.data() + sizeof(expected_hdr), creq, strlen(creq)) == 0);
    }

    // SELECT AID keeps its original prefix match: the canonical 13-byte
    // form (Le=0x00) and the extended-Le form are both accepted.
    {
        ndef_test_reset();
        ndef_set_message("sel-aid");
        const uint8_t sel_aid_ext_le[] = {
            0x00, 0xA4, 0x04, 0x00, 0x07,
            0xD2, 0x76, 0x00, 0x00, 0x85, 0x01, 0x01, 0x00, 0x00, 0x00
        };
        expect("SELECT AID canonical form -> 9000",
               apdu(SEL_AID, sizeof(SEL_AID)).sw() == 0x9000);
        expect("SELECT AID extended Le form -> 9000",
               apdu(sel_aid_ext_le, sizeof(sel_aid_ext_le)).sw() == 0x9000);
    }

    // ------------------------------------------------------------------
    // NCI 2.0 T4T card-emulation config bytes and deactivation classifier.
    // ------------------------------------------------------------------
    {
        expect("NCI LI_A_RATS_TB1 uses param ID 0x58, FWI=8 (0x80)",
               nci_cmd_set_rats_tb1[0] == 0x20 && nci_cmd_set_rats_tb1[1] == 0x02 &&
               nci_cmd_set_rats_tb1[2] == 0x04 && nci_cmd_set_rats_tb1[3] == 0x01 &&
               nci_cmd_set_rats_tb1[4] == 0x58 && nci_cmd_set_rats_tb1[5] == 0x01 &&
               nci_cmd_set_rats_tb1[6] == 0x80);
        expect("NCI LI_A_RATS_TC1 uses param ID 0x5C, val 0x00",
               nci_cmd_set_rats_tc1[0] == 0x20 && nci_cmd_set_rats_tc1[1] == 0x02 &&
               nci_cmd_set_rats_tc1[2] == 0x04 && nci_cmd_set_rats_tc1[3] == 0x01 &&
               nci_cmd_set_rats_tc1[4] == 0x5C && nci_cmd_set_rats_tc1[5] == 0x01 &&
               nci_cmd_set_rats_tc1[6] == 0x00);
        expect("NCI LI_A_HIST_BY uses param ID 0x59",
               nci_cmd_set_hist_by[4] == 0x59 && nci_cmd_set_hist_by[5] == 0x03);
        expect("NCI LA_SEL_INFO uses param ID 0x32, SAK 0x20",
               nci_cmd_set_sel_info[4] == 0x32 && nci_cmd_set_sel_info[6] == 0x20);
        expect("NCI RF_DISCOVER_MAP routes ISO-DEP listen to ISO-DEP intf",
               nci_cmd_discover_map[0] == 0x21 && nci_cmd_discover_map[1] == 0x00 &&
               nci_cmd_discover_map[4] == 0x04 && nci_cmd_discover_map[5] == 0x02 &&
               nci_cmd_discover_map[6] == 0x02);
        expect("NCI RF_SET_LISTEN_MODE_ROUTING: 1 entry, ISO-DEP -> DH (as shipped)",
               nci_cmd_set_listen_routing[0] == 0x21 && nci_cmd_set_listen_routing[1] == 0x01 &&
               nci_cmd_set_listen_routing[2] == 0x07 && nci_cmd_set_listen_routing[3] == 0x00 &&
               nci_cmd_set_listen_routing[4] == 0x01 && nci_cmd_set_listen_routing[5] == 0x01 &&
               nci_cmd_set_listen_routing[6] == 0x03 && nci_cmd_set_listen_routing[7] == 0x00 &&
               nci_cmd_set_listen_routing[8] == 0x01 && nci_cmd_set_listen_routing[9] == 0x04);
        expect("NCI RF_DISCOVER passive NFC-A listen",
               nci_cmd_discover_cardemu[0] == 0x21 && nci_cmd_discover_cardemu[1] == 0x03 &&
               nci_cmd_discover_cardemu[4] == 0x80 && nci_cmd_discover_cardemu[5] == 0x01);
        expect("NCI RF_DEACTIVATE idle command bytes",
               nci_cmd_deactivate_idle[0] == 0x21 && nci_cmd_deactivate_idle[1] == 0x06 &&
               nci_cmd_deactivate_idle[2] == 0x01 && nci_cmd_deactivate_idle[3] == 0x00);

        expect("deactivate classify: IDLE -> RESTART",
               nci_classify_deactivate(NCI_DEACT_TYPE_IDLE) == NCI_DEACT_ACTION_RESTART);
        expect("deactivate classify: SLEEP -> WAIT_SLEEP",
               nci_classify_deactivate(NCI_DEACT_TYPE_SLEEP) == NCI_DEACT_ACTION_WAIT_SLEEP);
        expect("deactivate classify: SLEEP_AF -> WAIT_SLEEP",
               nci_classify_deactivate(NCI_DEACT_TYPE_SLEEP_AF) == NCI_DEACT_ACTION_WAIT_SLEEP);
        expect("deactivate classify: DISCOVERY -> NONE",
               nci_classify_deactivate(NCI_DEACT_TYPE_DISCOVERY) == NCI_DEACT_ACTION_NONE);
        expect("deactivate classify: unknown -> RESTART",
               nci_classify_deactivate(0xFF) == NCI_DEACT_ACTION_RESTART);
        expect("deactivate names non-empty",
               strcmp(nci_deact_type_name(NCI_DEACT_TYPE_SLEEP), "sleep") == 0 &&
               strcmp(nci_deact_reason_name(NCI_DEACT_REASON_DH), "dh") == 0 &&
                strcmp(nci_deact_reason_name(NCI_DEACT_REASON_RF_LOSS), "rf_loss") == 0);

        const uint64_t limit = (uint64_t)NCI_SLEEP_RECOVERY_MS * 1000;
        expect("sleep recovery: not due while not asleep",
               !nci_sleep_recovery_due(9000000, 0, limit));
        expect("sleep recovery: not due before NCI_SLEEP_RECOVERY_MS",
               !nci_sleep_recovery_due(1000000 + limit - 1, 1000000, limit));
        expect("sleep recovery: due at NCI_SLEEP_RECOVERY_MS",
               nci_sleep_recovery_due(1000000 + limit, 1000000, limit));
        expect("sleep recovery: never due on a clock that went backwards",
               !nci_sleep_recovery_due(500, 1000, limit));

        nci_trace_limiter_t lim = {};
        uint32_t sup = 99;
        bool burst_ok = true;
        for (uint32_t i = 0; i < NCI_TRACE_MAX_PER_WINDOW; i++) {
            if (!nci_trace_allow(&lim, 1000 + i, &sup) || sup != 0)
                burst_ok = false;
        }
        expect("trace limiter allows up to NCI_TRACE_MAX_PER_WINDOW in 1s", burst_ok);

        bool capped_ok = true;
        for (uint32_t i = 0; i < 5; i++) {
            if (nci_trace_allow(&lim, 1500 + i, &sup) || sup != 0)
                capped_ok = false;
        }
        expect("trace limiter suppresses excess frames within window", capped_ok);

        expect("trace limiter resets on next window and reports suppressed count",
               nci_trace_allow(&lim, 2000, &sup) && sup == 5);
        expect("trace limiter handles backwards timestamp safely",
               nci_trace_allow(&lim, 500, &sup) && sup == 0);

        char hexbuf[64];
        const uint8_t sample[] = {0x61, 0x06, 0x02, 0x01, 0x00};
        size_t nhex = nci_format_hex(sample, sizeof(sample), 64, hexbuf, sizeof(hexbuf));
        expect("nci_format_hex formats exact uppercase hex",
               nhex == 14 && strcmp(hexbuf, "61 06 02 01 00") == 0);
        nci_format_hex(sample, sizeof(sample), 3, hexbuf, sizeof(hexbuf));
        expect("nci_format_hex truncates at max_bytes with ellipsis",
               strcmp(hexbuf, "61 06 02...") == 0);
        char tiny[8];
        nci_format_hex(sample, sizeof(sample), 64, tiny, sizeof(tiny));
        expect("nci_format_hex respects small output buffer",
               strlen(tiny) < sizeof(tiny) && strstr(tiny, "...") != nullptr);
    }

    printf("\n%s (%d nfc test(s) failed)\n", g_failed ? "FAILED" : "ALL PASS", g_failed);
    return g_failed ? 1 : 0;
}
