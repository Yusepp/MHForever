#pragma once

// The cryptography of Friends (launcher/ui/src/friendNetwork.ts, nostr-tools): Nostr events signed with BIP-340
// Schnorr signatures, NIP-44 v2 encryption between two keys, the pair keys friends sign with, and friend codes. The wire
// format is the web launcher's to the byte: old and new launchers must stay friends.

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mhf::launcher::friends {

using Key = std::array<std::uint8_t, 32>; // a secret key, an x-only public key, a hash or a conversation key
using Signature = std::array<std::uint8_t, 64>;

std::string hex(const std::uint8_t *data, std::size_t size);
template <std::size_t N> std::string hex(const std::array<std::uint8_t, N> &a) { return hex(a.data(), N); }
// 64 hex digits (either case) -> 32 bytes.
std::optional<Key> key_of(std::string_view hex);

Key sha256(std::string_view data);
Key hmac_sha256(const Key &key, std::string_view data);

// A Nostr event (NIP-01).
struct Event {
    std::string id;     // hex SHA-256 of serialized()
    std::string pubkey; // hex x-only key of the signer
    std::int64_t created_at = 0;
    int kind = 0;
    std::vector<std::vector<std::string>> tags;
    std::string content;
    std::string sig; // hex BIP-340 signature of the id

    // [0,pubkey,created_at,kind,tags,content] as JSON.stringify writes it: what the id hashes.
    [[nodiscard]] std::string serialized() const;
    // The event as relays take it, {"id":…,"pubkey":…,…}.
    [[nodiscard]] std::string json() const;
};

// "AbC" as JSON.stringify quotes it (the escapes it uses, UTF-8 kept as it is).
std::string js_string(std::string_view text);

// Holds the secp256k1 context and a random generator. Not shared between threads: each thread has its own.
class Crypto {
public:
    Crypto();
    ~Crypto();
    Crypto(const Crypto &) = delete;
    Crypto &operator=(const Crypto &) = delete;

    Key random();
    [[nodiscard]] bool valid_secret(const Key &secret) const;
    // The x-only public key of a secret key; nothing for an invalid one (zero, or not below the curve order).
    [[nodiscard]] std::optional<Key> public_key(const Key &secret) const;

    // BIP-340: `aux` is the auxiliary randomness (random() when signing for real).
    [[nodiscard]] std::optional<Signature> sign(const Key &secret, const Key &message, const Key &aux) const;
    [[nodiscard]] bool verify(const Key &public_key, const Key &message, const Signature &sig) const;

    // An event signed by `secret`, with its id and signature (nostr-tools' finalizeEvent).
    Event finalize(int kind, std::int64_t created_at, std::vector<std::vector<std::string>> tags, std::string content,
                   const Key &secret);
    // The id is the hash of the event and the signature is the pubkey's (nostr-tools' verifyEvent).
    [[nodiscard]] bool verify(const Event &e) const;

    // NIP-44 v2: the key two players share, from one's secret key and the other's public key.
    [[nodiscard]] std::optional<Key> conversation_key(const Key &secret, const Key &public_key) const;
    // Text (1 to 65535 bytes) -> base64 payload; `nonce` is random() when encrypting for real.
    [[nodiscard]] static std::optional<std::string> encrypt(std::string_view text, const Key &conversation, const Key &nonce);
    std::optional<std::string> encrypt(std::string_view text, const Key &conversation);
    // Nothing when the payload is malformed, of another version, or its MAC does not match.
    [[nodiscard]] static std::optional<std::string> decrypt(std::string_view payload, const Key &conversation);

    // The key messages from `from` to `to` are signed with on `day` (days since 1970): both friends can make it, nobody
    // else. `conversation` is theirs.
    [[nodiscard]] Key pair_secret(const Key &conversation, std::int64_t day, std::string_view from, std::string_view to) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// NIP-44's padded length of a text of `size` bytes.
std::size_t padded_size(std::size_t size);

// ---------------------------------------------------------------- codes and what other players send

// The friend code of a public key (hex): the first 80 bits of SHA-256(key) in Crockford base32, 16 characters.
std::string friend_code_of(const Key &public_key);
// "k7q2-m9xa-4rtd-8ple" -> "K7Q2M9XA4RTD8PLE" (O reads as 0, I and L as 1); empty when it is not a friend code.
std::string friend_code(std::string_view text);
// "K7Q2M9XA4RTD8PLE" -> "K7Q2-M9XA-4RTD-8PLE".
std::string format_friend_code(std::string_view code);
// What a player announces their key under while "Let friends add me" is open.
std::string code_tag(std::string_view code);

bool is_key(std::string_view text);    // 64 lowercase hex digits
bool is_room(std::string_view text);   // empty, or a room code (8 Crockford base32 characters)
bool is_server(std::string_view text); // empty, or host[:port]
// A name from another player: no control characters or bidirectional overrides, at most `max` characters.
std::string clean_text(std::string_view text, std::size_t max);

} // namespace mhf::launcher::friends
