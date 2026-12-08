// Friends' cryptography against the public vectors (BIP-340 from bitcoin/bips, NIP-44 v2 from nostr-protocol/nips, in
// tests/data) and against values the web launcher's own code produces (friendNetwork.ts with nostr-tools 2.25.2): the
// wire format must stay the same, or old and new launchers stop being friends.

#include "check.hpp"
#include "friends/crypto.hpp"
#include "json.hpp"

#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace mhf::launcher;
using namespace mhf::launcher::friends;

namespace {

std::string read(const std::string &name) {
    std::ifstream in(std::string(MHF_TEST_DATA) + "/" + name, std::ios::binary);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

Key key(std::string_view text) { return key_of(text).value_or(Key{}); }

std::string repeat(std::string_view part, int times) {
    std::string out;
    for (int i = 0; i < times; ++i) out += part;
    return out;
}

std::vector<std::string> split(const std::string &line, char sep) {
    std::vector<std::string> out(1);
    for (const char c : line) {
        if (c == sep) out.emplace_back();
        else if (c != '\r') out.back() += c;
    }
    return out;
}

void test_bip340(Crypto &c) {
    std::istringstream csv(read("bip340-vectors.csv"));
    std::string line;
    std::getline(csv, line); // the header
    int checked = 0;
    while (std::getline(csv, line)) {
        const auto f = split(line, ',');
        if (f.size() < 7 || f[4].size() != 64) continue; // messages other than 32 bytes: not ours (nostr signs ids)
        const auto pub = key_of(f[2]);
        Signature sig{};
        const Key r = key(std::string_view(f[5]).substr(0, 64)), s = key(std::string_view(f[5]).substr(64));
        std::copy(r.begin(), r.end(), sig.begin());
        std::copy(s.begin(), s.end(), sig.begin() + 32);
        const bool expected = f[6] == "TRUE";
        MHF_CHECK((pub && c.verify(*pub, key(f[4]), sig)) == expected);
        if (!f[1].empty()) {
            MHF_CHECK(c.public_key(key(f[1])) == pub);
            MHF_CHECK(c.sign(key(f[1]), key(f[4]), key(f[3])) == sig);
        }
        ++checked;
    }
    MHF_CHECK(checked >= 15);
}

void test_nip44(Crypto &c) {
    const auto doc = Json::parse(read("nip44.vectors.json"));
    MHF_CHECK(doc.has_value());
    if (!doc) return;
    const Json &valid = (*doc)["v2"]["valid"];
    for (const Json &v : valid["get_conversation_key"].as_array()) {
        MHF_CHECK(c.conversation_key(key(v["sec1"].as_string()), key(v["pub2"].as_string())) == key_of(v["conversation_key"].as_string()));
    }
    for (const Json &v : valid["calc_padded_len"].as_array()) {
        MHF_CHECK(padded_size(static_cast<std::size_t>(v.as_array()[0].as_number())) ==
                  static_cast<std::size_t>(v.as_array()[1].as_number()));
    }
    for (const Json &v : valid["encrypt_decrypt"].as_array()) {
        const Key sec1 = key(v["sec1"].as_string()), sec2 = key(v["sec2"].as_string());
        const auto conv = c.conversation_key(sec1, c.public_key(sec2).value_or(Key{}));
        MHF_CHECK(conv == key_of(v["conversation_key"].as_string()));
        const std::string payload = v["payload"].as_string();
        MHF_CHECK(Crypto::encrypt(v["plaintext"].as_string(), *conv, key(v["nonce"].as_string())) == payload);
        MHF_CHECK(Crypto::decrypt(payload, *conv) == v["plaintext"].as_string());
    }
    for (const Json &v : valid["encrypt_decrypt_long_msg"].as_array()) {
        std::string text;
        for (int i = 0; i < static_cast<int>(v["repeat"].as_number()); ++i) text += v["pattern"].as_string();
        const auto payload = Crypto::encrypt(text, key(v["conversation_key"].as_string()), key(v["nonce"].as_string()));
        MHF_CHECK(payload && hex(sha256(*payload)) == v["payload_sha256"].as_string());
    }
    const Json &invalid = (*doc)["v2"]["invalid"];
    for (const Json &v : invalid["decrypt"].as_array()) {
        MHF_CHECK(!Crypto::decrypt(v["payload"].as_string(), key(v["conversation_key"].as_string())));
    }
    for (const Json &v : invalid["get_conversation_key"].as_array()) {
        MHF_CHECK(!c.conversation_key(key(v["sec1"].as_string()), key(v["pub2"].as_string())));
    }
    for (const Json &v : invalid["encrypt_msg_lengths"].as_array()) {
        MHF_CHECK(!Crypto::encrypt(std::string(static_cast<std::size_t>(v.as_number()), 'a'), Key{1}, Key{2}));
    }
}

// From the web launcher with nostr-tools: secrets 7f×32 and 2a×31 01; day 20430; nonce 11×32.
void test_web_values(Crypto &c) {
    const Key a = key(repeat("7f", 32));
    const Key b = key(repeat("2a", 31) + "01");
    const std::string A = "142715675faf8da1ecc4d51e0b9e539fa0d52fdd96ed60dbe99adb15d6b05ad9";
    const std::string B = "7ec413e16d2b310dd66452390bf4eacede74df6f0f697391ca2cfc9d89c9c9f0";
    MHF_CHECK(c.public_key(a) == key_of(A) && c.public_key(b) == key_of(B));
    MHF_CHECK(friend_code_of(key(A)) == "EP6KJ9C7W3CFBRC2" && friend_code_of(key(B)) == "BD4VSEETQWVBAQ4Y");
    MHF_CHECK(code_tag("EP6KJ9C7W3CFBRC2") == "627360ce26662283b03168e41ffa8f62");
    const auto conv = c.conversation_key(a, key(B));
    MHF_CHECK(conv && hex(*conv) == "81d16a4edfca822524f011a9a1137a0dcb48749c36b3ba02842984fb6a4ceaf3");
    MHF_CHECK(c.conversation_key(b, key(A)) == conv); // both sides share it
    const Key pair = c.pair_secret(*conv, 20430, A, B);
    MHF_CHECK(hex(pair) == "fddfab54eb620a5bd57f2e6306b174246d959e172be14a51ea23ebd5b751325b");
    MHF_CHECK(c.public_key(pair) == key_of("808131d81b28e9771bf2dc7e6b6b7573b4ae4d8e2f9619ffc3347c5f2105d111"));
    const std::string nonce_hex = repeat("11", 32);
    const std::string msg = R"({"t":"presence","name":"Hunter","playing":true,"game":"Freedom Unite","region":"Europe","server":"example.org:27312","room":""})";
    MHF_CHECK(Crypto::encrypt(msg, *conv, key(nonce_hex)) ==
              "AhERERERERERERERERERERERERERERERERERERERERERcZe31hbHep2sYelYsnCVkr/wAFQHQsllAU0raGth/1KVqM2POjX844lqbQ0IIMwBmGyHU02K5siOSBoO/"
              "WaK7BgMPgtw/n7+GihCmiQnum2czLxed0CHVtU5k/lWmuXhhsixVv8jP/iCudKLVoDGpuNAa9Q+MgU7EggESGzcrQvohfUwqwesG6JRJnZPhlU9wySHQ5dv7TIM9ujC3tXy4IEl");

    // The id hashes JSON.stringify's text: its escapes, raw UTF-8, U+2028 unescaped.
    Event e;
    e.kind = 21472;
    e.created_at = 1765000000;
    e.tags = {{"p", B}, {"t", code_tag("K7Q2M9XA4RTD8PLE")}};
    e.content = "a\"b\\c\n\x01\x1f \xc3\xa9 \xf0\x9f\x98\x80 \xe2\x80\xa8";
    e.pubkey = A;
    MHF_CHECK(hex(sha256(e.serialized())) == "508d1e72006fbef040bdfba1111ef5b96fd243a71a6cb2c3e3d01f875dc2a756");

    const Event signed_event = c.finalize(21471, 1765000000, {{"p", B}}, "hello", a);
    MHF_CHECK(signed_event.pubkey == A && c.verify(signed_event));
    Event forged = signed_event;
    forged.content = "hellp";
    MHF_CHECK(!c.verify(forged));
    const auto parsed = Json::parse(signed_event.json());
    MHF_CHECK(parsed && (*parsed)["id"].as_string() == signed_event.id && (*parsed)["kind"].as_number() == 21471);
}

void test_codes() {
    MHF_CHECK(friend_code("ep6k-j9c7-w3cf-brc2") == "EP6KJ9C7W3CFBRC2");
    MHF_CHECK(friend_code("K7Q2 M9XA 4RTD 8PLE") == "K7Q2M9XA4RTD8P1E"); // L reads as 1
    MHF_CHECK(friend_code("o000000000000000") == "0000000000000000");
    MHF_CHECK(friend_code("EP6KJ9C7W3CFBRC").empty() && friend_code("EP6KJ9C7W3CFBRCU").empty()); // short; U is not in it
    MHF_CHECK(format_friend_code("EP6KJ9C7W3CFBRC2") == "EP6K-J9C7-W3CF-BRC2");
    MHF_CHECK(is_room("") && is_room("K7Q2M9XA") && !is_room("K7Q2M9X") && !is_room("k7q2m9xa"));
    MHF_CHECK(is_server("") && is_server("example.org") && is_server("example.org:27312") && !is_server("a b") &&
              !is_server("host:") && !is_server("host:123456") && !is_server(":80"));
    MHF_CHECK(is_key(std::string(64, 'a')) && !is_key(std::string(64, 'A')) && !is_key(std::string(63, 'a')));
    // Control characters and bidirectional overrides go; length counts characters, not bytes.
    MHF_CHECK(clean_text("Hun\x07ter\xe2\x80\xae!", 24) == "Hunter!");
    MHF_CHECK(clean_text("\xc3\xa9\xc3\xa9\xc3\xa9", 2) == "\xc3\xa9\xc3\xa9");
    MHF_CHECK(clean_text("ab\xf0\x9f\x98\x80" "cd", 3) == "ab\xf0\x9f\x98\x80");
}

} // namespace

int main() {
    Crypto c;
    test_bip340(c);
    test_nip44(c);
    test_web_values(c);
    test_codes();
    return mhf::test::finish("friends_crypto");
}
