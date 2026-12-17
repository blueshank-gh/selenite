assert(selenite.sodium ~= nil, "selenite.sodium missing")

local function expect_function(table_value, name)
    assert(type(table_value) == "table", name .. " namespace missing")
    assert(type(table_value[name]) == "function", name .. " missing")
end

local function flip_last(value)
    return value:sub(1, -2) .. string.char((value:byte(-1) + 1) % 256)
end

local random = assert(selenite.sodium.randombytes(32))
assert(#random == 32, "randombytes length")
local zero_random, zero_random_err = selenite.sodium.randombytes(0)
assert(zero_random == nil and zero_random_err ~= nil, "randombytes rejects zero")
assert(zero_random_err.code == "invalid_argument", "randombytes error code")

expect_function(selenite.sodium.hash, "blake2b")
expect_function(selenite.sodium.hash, "sha256")
expect_function(selenite.sodium.hash, "sha512")

local hash_a = assert(selenite.sodium.hash.blake2b("hello"))
local hash_b = assert(selenite.sodium.hash.blake2b("hello"))
assert(#hash_a == 32, "blake2b default length")
assert(hash_a == hash_b, "blake2b determinism")
local hash_long = assert(selenite.sodium.hash.blake2b("hello", 64))
assert(#hash_long == 64 and hash_long ~= hash_a, "blake2b outlen")
local bad_hash, bad_hash_err = selenite.sodium.hash.blake2b("hello", 8)
assert(bad_hash == nil and bad_hash_err ~= nil, "blake2b rejects short outlen")
assert(#assert(selenite.sodium.hash.sha256("hello")) == 32, "sha256 length")
assert(#assert(selenite.sodium.hash.sha512("hello")) == 64, "sha512 length")

expect_function(selenite.sodium.hmac, "key256")
expect_function(selenite.sodium.hmac, "sha256")
expect_function(selenite.sodium.hmac, "key512")
expect_function(selenite.sodium.hmac, "sha512")
expect_function(selenite.sodium.hmac, "key512256")
expect_function(selenite.sodium.hmac, "sha512256")

local hmac_key_256 = assert(selenite.sodium.hmac.key256())
assert(#hmac_key_256 == 32, "hmac key256 length")
local hmac_tag_256_a = assert(selenite.sodium.hmac.sha256("data", hmac_key_256))
local hmac_tag_256_b = assert(selenite.sodium.hmac.sha256("data", hmac_key_256))
assert(#hmac_tag_256_a == 32 and hmac_tag_256_a == hmac_tag_256_b, "hmac sha256 determinism")
local hmac_key_512 = assert(selenite.sodium.hmac.key512())
assert(#hmac_key_512 == 32, "hmac key512 length")
assert(#assert(selenite.sodium.hmac.sha512("data", hmac_key_512)) == 64, "hmac sha512 length")
local hmac_key_512256 = assert(selenite.sodium.hmac.key512256())
assert(#hmac_key_512256 == 32, "hmac key512256 length")
assert(#assert(selenite.sodium.hmac.sha512256("data", hmac_key_512256)) == 32, "hmac sha512256 length")
local bad_hmac, bad_hmac_err = selenite.sodium.hmac.sha256("data", "short")
assert(bad_hmac == nil and bad_hmac_err ~= nil, "hmac rejects short key")

expect_function(selenite.sodium.sign, "keypair")
expect_function(selenite.sodium.sign, "sign")
expect_function(selenite.sodium.sign, "verify")

local sign_public, sign_secret = selenite.sodium.sign.keypair()
assert(#sign_public == 32 and #sign_secret == 64, "sign keypair lengths")
local signature = assert(selenite.sodium.sign.sign("sign me", sign_secret))
assert(#signature == 64, "signature length")
assert(selenite.sodium.sign.verify("sign me", signature, sign_public) == true, "verify accepts signature")
assert(selenite.sodium.sign.verify("sign me!", signature, sign_public) == false, "verify rejects tampered message")
assert(selenite.sodium.sign.verify("sign me", flip_last(signature), sign_public) == false, "verify rejects tampered signature")
local bad_signature, bad_signature_err = selenite.sodium.sign.verify("sign me", "short", sign_public)
assert(bad_signature == false and bad_signature_err ~= nil, "verify rejects short signature")

expect_function(selenite.sodium.secretbox, "keygen")
expect_function(selenite.sodium.secretbox, "nonce")
expect_function(selenite.sodium.secretbox, "encrypt")
expect_function(selenite.sodium.secretbox, "decrypt")
expect_function(selenite.sodium.secretbox, "encode")
expect_function(selenite.sodium.secretbox, "decode")

local secretbox_key = assert(selenite.sodium.secretbox.keygen())
assert(#secretbox_key == 32, "secretbox key length")
local secretbox_nonce = assert(selenite.sodium.secretbox.nonce())
assert(#secretbox_nonce == 24, "secretbox nonce length")
local secretbox_ciphertext = assert(selenite.sodium.secretbox.encrypt("secret message", secretbox_key, secretbox_nonce))
assert(#secretbox_ciphertext == #"secret message" + 16, "secretbox ciphertext length")
assert(selenite.sodium.secretbox.decrypt(secretbox_ciphertext, secretbox_key, secretbox_nonce) == "secret message", "secretbox round trip")
local tampered_secretbox, tampered_secretbox_err =
    selenite.sodium.secretbox.decrypt(flip_last(secretbox_ciphertext), secretbox_key, secretbox_nonce)
assert(tampered_secretbox == nil and tampered_secretbox_err ~= nil, "secretbox tamper failure")
assert(tampered_secretbox_err.code == "crypto_error", "secretbox tamper error code")
local packed_secretbox = assert(selenite.sodium.secretbox.encode("secret message", secretbox_key))
assert(#packed_secretbox == 24 + #"secret message" + 16, "secretbox encode length")
assert(selenite.sodium.secretbox.decode(packed_secretbox, secretbox_key) == "secret message", "secretbox encode round trip")
local bad_secretbox, bad_secretbox_err = selenite.sodium.secretbox.encrypt("x", secretbox_key, "short")
assert(bad_secretbox == nil and bad_secretbox_err ~= nil, "secretbox rejects short nonce")

expect_function(selenite.sodium.box, "keypair")
expect_function(selenite.sodium.box, "nonce")
expect_function(selenite.sodium.box, "encrypt")
expect_function(selenite.sodium.box, "decrypt")
expect_function(selenite.sodium.box, "encode")
expect_function(selenite.sodium.box, "decode")

local alice_public, alice_secret = selenite.sodium.box.keypair()
local bob_public, bob_secret = selenite.sodium.box.keypair()
assert(#alice_public == 32 and #alice_secret == 32, "box keypair lengths")
local box_nonce = assert(selenite.sodium.box.nonce())
assert(#box_nonce == 24, "box nonce length")
local box_ciphertext = assert(selenite.sodium.box.encrypt("box message", box_nonce, bob_public, alice_secret))
assert(selenite.sodium.box.decrypt(box_ciphertext, box_nonce, alice_public, bob_secret) == "box message", "box round trip")
local box_tampered, box_tampered_err =
    selenite.sodium.box.decrypt(flip_last(box_ciphertext), box_nonce, alice_public, bob_secret)
assert(box_tampered == nil and box_tampered_err ~= nil, "box tamper failure")
local packed_box = assert(selenite.sodium.box.encode("box message", bob_public, alice_secret))
assert(selenite.sodium.box.decode(packed_box, alice_public, bob_secret) == "box message", "box encode round trip")

local aead = selenite.sodium.aead
assert(type(aead) == "table", "aead namespace missing")
assert(aead.chachapoly == aead.chacha20poly1305, "chachapoly alias")
assert(aead.xchachapoly == aead.xchacha20poly1305, "xchachapoly alias")
assert(aead.gcm == aead.aes256gcm, "gcm alias")
assert(aead.aegis == aead.aegis256, "aegis alias")

local function test_aead(name, namespace, nonce_length)
    assert(type(namespace) == "table", name .. " namespace missing")
    for _, function_name in ipairs({ "nonce", "key", "encrypt", "decrypt", "encode", "decode" }) do
        assert(type(namespace[function_name]) == "function", name .. "." .. function_name .. " missing")
    end

    local nonce = assert(namespace.nonce())
    assert(#nonce == nonce_length, name .. " nonce length")
    local key = assert(namespace.key())
    assert(#key == 32, name .. " key length")

    local message = "aead message"
    local ciphertext, encrypt_err = namespace.encrypt(message, key, nonce)
    if ciphertext == nil then
        assert(encrypt_err ~= nil and encrypt_err.code == "unsupported", name .. " unexpected encrypt error")
        local packed, encode_err = namespace.encode(message, key)
        assert(packed == nil and encode_err ~= nil and encode_err.code == "unsupported", name .. " encode unsupported")
        return false
    end

    assert(#ciphertext > #message, name .. " ciphertext length")
    assert(namespace.decrypt(ciphertext, key, nonce) == message, name .. " decrypt round trip")
    local tampered, tampered_err = namespace.decrypt(flip_last(ciphertext), key, nonce)
    assert(tampered == nil and tampered_err ~= nil, name .. " tamper failure")

    local packed = assert(namespace.encode(message, key))
    assert(namespace.decode(packed, key) == message, name .. " encode round trip")
    local tampered_packed, tampered_packed_err = namespace.decode(flip_last(packed), key)
    assert(tampered_packed == nil and tampered_packed_err ~= nil, name .. " decode tamper failure")
    return true
end

local base_key = assert(aead.chacha20poly1305.key("context"))
assert(#base_key == 32, "aead derived key length")
assert(base_key == selenite.sodium.hash.blake2b("context"), "aead key(base) derivation")
local salted_key = assert(aead.chacha20poly1305.key("context", "salt"))
assert(salted_key == selenite.sodium.hash.blake2b("salt" .. "context"), "aead key(base, salt) derivation")
assert(#assert(aead.chacha20poly1305.key()) == 32, "aead random key length")

local chacha_ok = test_aead("chacha20poly1305", aead.chacha20poly1305, 12)
assert(chacha_ok == true, "chacha20poly1305 should be available")
local xchacha_ok = test_aead("xchacha20poly1305", aead.xchacha20poly1305, 24)
assert(xchacha_ok == true, "xchacha20poly1305 should be available")
local aes_ok = test_aead("aes256gcm", aead.aes256gcm, 12)
local aegis_ok = test_aead("aegis256", aead.aegis256, 32)

print("AEAD aes256gcm=" .. tostring(aes_ok) .. " aegis256=" .. tostring(aegis_ok))
print("E2E_SODIUM_OK")
