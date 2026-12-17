#pragma once

#include "dyn_sol/dyn_sol.hpp"

namespace selenite
{
    int sodium_randombytes(lua_State* L);

    int sodium_hash_blake2b(lua_State* L);
    int sodium_hash_sha256(lua_State* L);
    int sodium_hash_sha512(lua_State* L);

    int sodium_hmac_key256(lua_State* L);
    int sodium_hmac_sha256(lua_State* L);
    int sodium_hmac_key512(lua_State* L);
    int sodium_hmac_sha512(lua_State* L);
    int sodium_hmac_key512256(lua_State* L);
    int sodium_hmac_sha512256(lua_State* L);

    int sodium_sign_keypair(lua_State* L);
    int sodium_sign(lua_State* L);
    int sodium_sign_verify(lua_State* L);

    int sodium_secretbox_keygen(lua_State* L);
    int sodium_secretbox_nonce(lua_State* L);
    int sodium_secretbox_encrypt(lua_State* L);
    int sodium_secretbox_decrypt(lua_State* L);
    int sodium_secretbox_encode(lua_State* L);
    int sodium_secretbox_decode(lua_State* L);

    int sodium_box_keypair(lua_State* L);
    int sodium_box_nonce(lua_State* L);
    int sodium_box_encrypt(lua_State* L);
    int sodium_box_decrypt(lua_State* L);
    int sodium_box_encode(lua_State* L);
    int sodium_box_decode(lua_State* L);

    int sodium_aead_nonce(lua_State* L);
    int sodium_aead_key(lua_State* L);
    int sodium_aead_encrypt(lua_State* L);
    int sodium_aead_decrypt(lua_State* L);
    int sodium_aead_encode(lua_State* L);
    int sodium_aead_decode(lua_State* L);
} // namespace selenite
