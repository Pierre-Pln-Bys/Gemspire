#include "epsilon.hpp"

#include <memory>

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

using nlohmann::json;

namespace epsilon {

bool base64url_decode(const std::string& in, std::string& out)
{
    out.clear();
    unsigned int buffer = 0;
    int bits = 0;
    for (unsigned char c : in) {
        int value;
        if (c >= 'A' && c <= 'Z') {
            value = c - 'A';
        } else if (c >= 'a' && c <= 'z') {
            value = c - 'a' + 26;
        } else if (c >= '0' && c <= '9') {
            value = c - '0' + 52;
        } else if (c == '-') {
            value = 62;
        } else if (c == '_') {
            value = 63;
        } else {
            return false;
        }
        buffer = (buffer << 6) | static_cast<unsigned int>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((buffer >> bits) & 0xFF));
        }
    }
    return true;
}

static bool ed25519_verify(const std::string& pem, const std::string& message, const std::string& signature)
{
    std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), BIO_free);
    if (!bio) {
        return false;
    }
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(PEM_read_bio_PUBKEY(bio.get(), nullptr, nullptr, nullptr),
                                                            EVP_PKEY_free);
    if (!key || EVP_PKEY_id(key.get()) != EVP_PKEY_ED25519) {
        return false;
    }
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!ctx || EVP_DigestVerifyInit(ctx.get(), nullptr, nullptr, nullptr, key.get()) != 1) {
        return false;
    }
    return EVP_DigestVerify(ctx.get(), reinterpret_cast<const unsigned char*>(signature.data()), signature.size(),
                            reinterpret_cast<const unsigned char*>(message.data()), message.size())
           == 1;
}

std::string verify_token(const std::string& token, const std::string& public_key_pem, const std::string& issuer,
                         const std::string& audience, long long now, json& claims)
{
    size_t first = token.find('.');
    size_t second = first == std::string::npos ? first : token.find('.', first + 1);
    if (token.size() > 4096 || second == std::string::npos || token.find('.', second + 1) != std::string::npos) {
        return "Malformed sign-in token.";
    }
    std::string header_text;
    std::string claims_text;
    std::string signature;
    if (!base64url_decode(token.substr(0, first), header_text)
        || !base64url_decode(token.substr(first + 1, second - first - 1), claims_text)
        || !base64url_decode(token.substr(second + 1), signature)) {
        return "Malformed sign-in token.";
    }
    json header = json::parse(header_text, nullptr, false);
    claims = json::parse(claims_text, nullptr, false);
    if (header.is_discarded() || !header.is_object() || claims.is_discarded() || !claims.is_object()) {
        return "Malformed sign-in token.";
    }
    if (header.value("alg", std::string()) != "EdDSA") {
        return "Sign-in token refused.";
    }
    if (public_key_pem.empty() || !ed25519_verify(public_key_pem, token.substr(0, second), signature)) {
        return "Invalid sign-in token signature.";
    }
    if (!claims.contains("iss") || claims["iss"] != issuer || !claims.contains("aud") || claims["aud"] != audience) {
        return "This sign-in token is for another game.";
    }
    if (!claims.contains("exp") || !claims["exp"].is_number_integer() || claims["exp"].get<long long>() + 5 < now) {
        return "Sign-in expired. Start again from the game.";
    }
    if (claims.contains("iat") && claims["iat"].is_number_integer() && claims["iat"].get<long long>() - 5 > now) {
        return "Sign-in token from the future.";
    }
    return "";
}

}  // namespace epsilon
