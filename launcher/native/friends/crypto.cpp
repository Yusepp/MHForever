#include "crypto.hpp"

#include <mbedtls/base64.h>
#include <mbedtls/chacha20.h>
#include <mbedtls/constant_time.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/hkdf.h>
#include <mbedtls/md.h>
#include <mbedtls/sha256.h>
#include <secp256k1.h>
#include <secp256k1_ecdh.h>
#include <secp256k1_extrakeys.h>
#include <secp256k1_schnorrsig.h>

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace mhf::launcher::friends {

namespace {

constexpr std::string_view kAlphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ"; // Crockford base32, as room codes

const auto *const kSha256 = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

const auto *bytes(std::string_view s) { return reinterpret_cast<const unsigned char *>(s.data()); }

} // namespace

std::string hex(const std::uint8_t *data, std::size_t size) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out(size * 2, '0');
    for (std::size_t i = 0; i < size; ++i) {
        out[i * 2] = kDigits[data[i] >> 4];
        out[i * 2 + 1] = kDigits[data[i] & 15];
    }
    return out;
}

std::optional<Key> key_of(std::string_view text) {
    if (text.size() != 64) return std::nullopt;
    Key k{};
    for (std::size_t i = 0; i < 32; ++i) {
        const int hi = hex_digit(text[i * 2]), lo = hex_digit(text[i * 2 + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        k[i] = static_cast<std::uint8_t>(hi << 4 | lo);
    }
    return k;
}

Key sha256(std::string_view data) {
    Key out{};
    mbedtls_sha256(bytes(data), data.size(), out.data(), 0);
    return out;
}

Key hmac_sha256(const Key &key, std::string_view data) {
    Key out{};
    mbedtls_md_hmac(kSha256, key.data(), key.size(), bytes(data), data.size(), out.data());
    return out;
}

std::string js_string(std::string_view text) {
    std::string out = "\"";
    for (const char ch : text) {
        const auto c = static_cast<unsigned char>(ch);
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                static constexpr char kDigits[] = "0123456789abcdef";
                out += "\\u00";
                out += kDigits[c >> 4];
                out += kDigits[c & 15];
            } else {
                out += ch;
            }
        }
    }
    return out + '"';
}

namespace {
std::string tags_json(const std::vector<std::vector<std::string>> &tags) {
    std::string out = "[";
    for (std::size_t i = 0; i < tags.size(); ++i) {
        out += i > 0 ? ",[" : "[";
        for (std::size_t j = 0; j < tags[i].size(); ++j) out += (j > 0 ? "," : "") + js_string(tags[i][j]);
        out += ']';
    }
    return out + ']';
}
} // namespace

std::string Event::serialized() const {
    return "[0," + js_string(pubkey) + "," + std::to_string(created_at) + "," + std::to_string(kind) + "," + tags_json(tags) +
           "," + js_string(content) + "]";
}

std::string Event::json() const {
    return R"({"kind":)" + std::to_string(kind) + R"(,"created_at":)" + std::to_string(created_at) + R"(,"tags":)" +
           tags_json(tags) + R"(,"content":)" + js_string(content) + R"(,"pubkey":")" + pubkey + R"(","id":")" + id +
           R"(","sig":")" + sig + "\"}";
}

// ---------------------------------------------------------------- Crypto

struct Crypto::Impl {
    secp256k1_context *ctx = nullptr;
    mbedtls_entropy_context entropy{};
    mbedtls_ctr_drbg_context drbg{};

    Impl() {
        mbedtls_entropy_init(&entropy);
        mbedtls_ctr_drbg_init(&drbg);
        ctx = secp256k1_context_create(SECP256K1_CONTEXT_NONE);
        static constexpr std::string_view kPersonal = "mhf-friends";
        if (ctx == nullptr || mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy, bytes(kPersonal), kPersonal.size()) != 0) {
            release();
            throw std::runtime_error("friends: no secure random source");
        }
    }
    ~Impl() { release(); }
    Impl(const Impl &) = delete;
    Impl &operator=(const Impl &) = delete;
    void release() {
        if (ctx != nullptr) secp256k1_context_destroy(ctx);
        ctx = nullptr;
        mbedtls_ctr_drbg_free(&drbg);
        mbedtls_entropy_free(&entropy);
    }
};

Crypto::Crypto() : impl_(std::make_unique<Impl>()) {
    const Key seed = random(); // blinds the signing against side channels
    if (secp256k1_context_randomize(impl_->ctx, seed.data()) == 0) throw std::runtime_error("friends: secp256k1 context");
}

Crypto::~Crypto() = default;

Key Crypto::random() {
    Key k{};
    if (mbedtls_ctr_drbg_random(&impl_->drbg, k.data(), k.size()) != 0) throw std::runtime_error("friends: random");
    return k;
}

bool Crypto::valid_secret(const Key &secret) const { return secp256k1_ec_seckey_verify(impl_->ctx, secret.data()) == 1; }

std::optional<Key> Crypto::public_key(const Key &secret) const {
    secp256k1_keypair pair;
    secp256k1_xonly_pubkey x;
    Key out{};
    if (secp256k1_keypair_create(impl_->ctx, &pair, secret.data()) != 1 ||
        secp256k1_keypair_xonly_pub(impl_->ctx, &x, nullptr, &pair) != 1 ||
        secp256k1_xonly_pubkey_serialize(impl_->ctx, out.data(), &x) != 1) {
        return std::nullopt;
    }
    return out;
}

std::optional<Signature> Crypto::sign(const Key &secret, const Key &message, const Key &aux) const {
    secp256k1_keypair pair;
    Signature sig{};
    if (secp256k1_keypair_create(impl_->ctx, &pair, secret.data()) != 1 ||
        secp256k1_schnorrsig_sign32(impl_->ctx, sig.data(), message.data(), &pair, aux.data()) != 1) {
        return std::nullopt;
    }
    return sig;
}

bool Crypto::verify(const Key &public_key, const Key &message, const Signature &sig) const {
    secp256k1_xonly_pubkey x;
    return secp256k1_xonly_pubkey_parse(impl_->ctx, &x, public_key.data()) == 1 &&
           secp256k1_schnorrsig_verify(impl_->ctx, sig.data(), message.data(), message.size(), &x) == 1;
}

Event Crypto::finalize(int kind, std::int64_t created_at, std::vector<std::vector<std::string>> tags, std::string content,
                       const Key &secret) {
    Event e;
    e.kind = kind;
    e.created_at = created_at;
    e.tags = std::move(tags);
    e.content = std::move(content);
    const auto pub = public_key(secret);
    if (!pub) throw std::invalid_argument("friends: invalid secret key");
    e.pubkey = hex(*pub);
    const Key id = sha256(e.serialized());
    e.id = hex(id);
    const auto sig = sign(secret, id, random());
    if (!sig) throw std::invalid_argument("friends: invalid secret key");
    e.sig = hex(*sig);
    return e;
}

bool Crypto::verify(const Event &e) const {
    const auto pub = key_of(e.pubkey);
    const auto id = key_of(e.id);
    if (!pub || !id || e.sig.size() != 128 || hex(sha256(e.serialized())) != e.id) return false;
    Signature sig{};
    const auto first = key_of(std::string_view(e.sig).substr(0, 64)), second = key_of(std::string_view(e.sig).substr(64));
    if (!first || !second) return false;
    std::copy(first->begin(), first->end(), sig.begin());
    std::copy(second->begin(), second->end(), sig.begin() + 32);
    return verify(*pub, *id, sig);
}

// ---------------------------------------------------------------- NIP-44 v2

std::optional<Key> Crypto::conversation_key(const Key &secret, const Key &public_key) const {
    std::array<std::uint8_t, 33> compressed{0x02};
    std::copy(public_key.begin(), public_key.end(), compressed.begin() + 1);
    secp256k1_pubkey pub;
    Key shared{};
    // The shared point's x coordinate, unhashed.
    const auto x_only = [](unsigned char *out, const unsigned char *x, const unsigned char *, void *) {
        std::memcpy(out, x, 32);
        return 1;
    };
    if (secp256k1_ec_pubkey_parse(impl_->ctx, &pub, compressed.data(), compressed.size()) != 1 ||
        secp256k1_ecdh(impl_->ctx, shared.data(), &pub, secret.data(), x_only, nullptr) != 1) {
        return std::nullopt;
    }
    Key out{};
    static constexpr std::string_view kSalt = "nip44-v2";
    mbedtls_md_hmac(kSha256, bytes(kSalt), kSalt.size(), shared.data(), shared.size(), out.data()); // HKDF-extract
    return out;
}

std::size_t padded_size(std::size_t size) {
    if (size <= 32) return 32;
    std::size_t next = 1;
    while (next < size) next <<= 1; // the next power of two at or above size (size - 1 rounded up, as the spec)
    const std::size_t chunk = next <= 256 ? 32 : next / 8;
    return chunk * ((size - 1) / chunk + 1);
}

namespace {

struct MessageKeys {
    std::array<std::uint8_t, 32> chacha_key;
    std::array<std::uint8_t, 12> chacha_nonce;
    std::array<std::uint8_t, 32> hmac_key;
};

MessageKeys message_keys(const Key &conversation, const Key &nonce) {
    std::array<std::uint8_t, 76> okm{};
    mbedtls_hkdf_expand(kSha256, conversation.data(), conversation.size(), nonce.data(), nonce.size(), okm.data(), okm.size());
    MessageKeys k{};
    std::copy_n(okm.begin(), 32, k.chacha_key.begin());
    std::copy_n(okm.begin() + 32, 12, k.chacha_nonce.begin());
    std::copy_n(okm.begin() + 44, 32, k.hmac_key.begin());
    return k;
}

Key mac_of(const MessageKeys &k, const std::uint8_t *nonce, const std::uint8_t *cipher, std::size_t size) {
    std::vector<std::uint8_t> data(nonce, nonce + 32);
    data.insert(data.end(), cipher, cipher + size);
    Key out{};
    mbedtls_md_hmac(kSha256, k.hmac_key.data(), k.hmac_key.size(), data.data(), data.size(), out.data());
    return out;
}

} // namespace

std::optional<std::string> Crypto::encrypt(std::string_view text, const Key &conversation, const Key &nonce) {
    if (text.empty() || text.size() > 65535) return std::nullopt;
    const MessageKeys k = message_keys(conversation, nonce);
    std::vector<std::uint8_t> padded(2 + padded_size(text.size()), 0);
    padded[0] = static_cast<std::uint8_t>(text.size() >> 8);
    padded[1] = static_cast<std::uint8_t>(text.size() & 0xff);
    std::memcpy(padded.data() + 2, text.data(), text.size());
    std::vector<std::uint8_t> payload(1 + 32 + padded.size() + 32);
    payload[0] = 2;
    std::copy(nonce.begin(), nonce.end(), payload.begin() + 1);
    std::uint8_t *cipher = payload.data() + 33;
    mbedtls_chacha20_crypt(k.chacha_key.data(), k.chacha_nonce.data(), 0, padded.size(), padded.data(), cipher);
    const Key mac = mac_of(k, nonce.data(), cipher, padded.size());
    std::copy(mac.begin(), mac.end(), payload.end() - 32);
    std::string out(4 * ((payload.size() + 2) / 3) + 1, '\0');
    std::size_t written = 0;
    mbedtls_base64_encode(reinterpret_cast<unsigned char *>(out.data()), out.size(), &written, payload.data(), payload.size());
    out.resize(written);
    return out;
}

std::optional<std::string> Crypto::encrypt(std::string_view text, const Key &conversation) {
    return encrypt(text, conversation, random());
}

std::optional<std::string> Crypto::decrypt(std::string_view payload, const Key &conversation) {
    if (payload.size() < 132 || payload.size() > 87472 || payload[0] == '#') return std::nullopt;
    std::vector<std::uint8_t> data(payload.size());
    std::size_t size = 0;
    if (mbedtls_base64_decode(data.data(), data.size(), &size, bytes(payload), payload.size()) != 0) return std::nullopt;
    if (size < 99 || size > 65603 || data[0] != 2) return std::nullopt;
    const std::uint8_t *nonce = data.data() + 1;
    const std::uint8_t *cipher = nonce + 32;
    const std::size_t cipher_size = size - 1 - 32 - 32;
    Key n{};
    std::copy_n(nonce, 32, n.begin());
    const MessageKeys k = message_keys(conversation, n);
    const Key mac = mac_of(k, nonce, cipher, cipher_size);
    if (mbedtls_ct_memcmp(mac.data(), data.data() + size - 32, 32) != 0) return std::nullopt;
    std::vector<std::uint8_t> padded(cipher_size);
    mbedtls_chacha20_crypt(k.chacha_key.data(), k.chacha_nonce.data(), 0, cipher_size, cipher, padded.data());
    const std::size_t length = static_cast<std::size_t>(padded[0]) << 8 | padded[1];
    if (length == 0 || padded.size() != 2 + padded_size(length)) return std::nullopt;
    return std::string(reinterpret_cast<const char *>(padded.data() + 2), length);
}

Key Crypto::pair_secret(const Key &conversation, std::int64_t day, std::string_view from, std::string_view to) const {
    Key secret = hmac_sha256(conversation, "mhf-pair:" + std::to_string(day) + ":" + std::string(from) + ":" + std::string(to));
    // Not a valid key (about one in 2^128): hash again.
    while (!valid_secret(secret)) secret = sha256(std::string_view(reinterpret_cast<const char *>(secret.data()), secret.size()));
    return secret;
}

// ---------------------------------------------------------------- codes

std::string friend_code_of(const Key &public_key) {
    const Key digest = sha256(std::string_view(reinterpret_cast<const char *>(public_key.data()), public_key.size()));
    unsigned bits = 0, acc = 0;
    std::string code;
    for (std::size_t i = 0; code.size() < 16;) {
        if (bits < 5) {
            acc = ((acc << 8) | digest[i++]) & 0xffff;
            bits += 8;
        }
        code += kAlphabet[(acc >> (bits - 5)) & 31];
        bits -= 5;
    }
    return code;
}

std::string friend_code(std::string_view text) {
    std::string code;
    for (const char raw : text) {
        if (raw == '-' || raw == ' ') continue;
        char c = raw >= 'a' && raw <= 'z' ? static_cast<char>(raw - 'a' + 'A') : raw;
        if (c == 'O') c = '0';
        if (c == 'I' || c == 'L') c = '1';
        if (kAlphabet.find(c) == std::string_view::npos) return "";
        code += c;
    }
    return code.size() == 16 ? code : "";
}

std::string format_friend_code(std::string_view code) {
    if (code.size() != 16) return std::string(code);
    std::string out;
    for (std::size_t i = 0; i < 16; i += 4) out += (i > 0 ? "-" : "") + std::string(code.substr(i, 4));
    return out;
}

std::string code_tag(std::string_view code) {
    return hex(sha256("mhf-friend-code:" + std::string(code))).substr(0, 32);
}

bool is_key(std::string_view text) {
    return text.size() == 64 && std::all_of(text.begin(), text.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

bool is_room(std::string_view text) {
    return text.empty() ||
           (text.size() == 8 && std::all_of(text.begin(), text.end(), [](char c) { return kAlphabet.find(c) != std::string_view::npos; }));
}

// ^([A-Za-z0-9._-]+(:[0-9]{1,5})?)?$, at most 253 characters.
bool is_server(std::string_view text) {
    if (text.size() > 253) return false;
    if (text.empty()) return true;
    const std::size_t colon = text.find(':');
    const std::string_view host = text.substr(0, colon);
    const auto host_char = [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
    };
    if (host.empty() || !std::all_of(host.begin(), host.end(), host_char)) return false;
    if (colon == std::string_view::npos) return true;
    const std::string_view port = text.substr(colon + 1);
    return !port.empty() && port.size() <= 5 && std::all_of(port.begin(), port.end(), [](char c) { return c >= '0' && c <= '9'; });
}

std::string clean_text(std::string_view text, std::size_t max) {
    std::string out;
    std::size_t count = 0;
    for (std::size_t i = 0; i < text.size() && count < max;) {
        const auto c = static_cast<unsigned char>(text[i]);
        const std::size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
        if (i + len > text.size()) break;
        char32_t cp = len == 1 ? c : c & (0x7f >> len);
        for (std::size_t j = 1; j < len; ++j) cp = cp << 6 | (static_cast<unsigned char>(text[i + j]) & 0x3f);
        const bool dropped = cp <= 0x1f || (cp >= 0x7f && cp <= 0x9f) || cp == 0x200e || cp == 0x200f ||
                             (cp >= 0x202a && cp <= 0x202e) || (cp >= 0x2066 && cp <= 0x2069);
        if (!dropped) {
            out.append(text.substr(i, len));
            ++count;
        }
        i += len;
    }
    return out;
}

} // namespace mhf::launcher::friends
