local hash = selenite.hash
local hex = selenite.codecs.hex.encode

assert(type(hash) == "table", "selenite.hash missing")
assert(type(hash.crc32) == "function", "hash.crc32 missing")
assert(type(hash.crc32c) == "function", "hash.crc32c missing")
assert(type(hash.adler32) == "function", "hash.adler32 missing")
assert(type(hash.sha256) == "function", "hash.sha256 missing")

assert(hash.crc32("") == 0, "crc32 empty")
assert(hash.crc32c("") == 0, "crc32c empty")
assert(hash.adler32("") == 1, "adler32 empty")
assert(hash.crc32("123456789") == 3421780262, "crc32 vector")
assert(hash.crc32c("123456789") == 3808858755, "crc32c vector")
assert(hash.adler32("Wikipedia") == 300286872, "adler32 vector")

assert(hash.crc32("56789", hash.crc32("1234")) == hash.crc32("123456789"), "crc32 seed chaining")
assert(hash.crc32c("56789", hash.crc32c("1234")) == hash.crc32c("123456789"), "crc32c seed chaining")
assert(hash.adler32("pedia", hash.adler32("Wiki")) == hash.adler32("Wikipedia"), "adler32 seed chaining")

local empty_digest = hash.sha256("")
assert(#empty_digest == 32, "sha256 empty digest length")
assert(hex(empty_digest) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "sha256 empty digest")
assert(hex(hash.sha256("abc")) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "sha256 abc digest")

local binary = "\0\1\2\255" .. string.rep("x", 1000)
assert(#hash.sha256(binary) == 32, "sha256 binary digest length")
assert(hash.crc32(binary) == hash.crc32(string.rep("x", 1000), hash.crc32("\0\1\2\255")), "crc32 binary chaining")

local value, err = hash.crc32()
assert(value == nil and err.code == "invalid_argument" and err.module == "hash", "crc32 missing data")
value, err = hash.crc32("data", -1)
assert(value == nil and err.code == "invalid_argument" and err.module == "hash", "crc32 negative seed")
value, err = hash.crc32("data", 4294967296)
assert(value == nil and err.code == "invalid_argument", "crc32 oversized seed")
value, err = hash.crc32c("data", "seed")
assert(value == nil and err.code == "invalid_argument", "crc32c string seed")
value, err = hash.adler32("data", 4294967296)
assert(value == nil and err.code == "invalid_argument", "adler32 oversized seed")
value, err = hash.sha256(123)
assert(value == nil and err.code == "invalid_argument" and err.module == "hash", "sha256 non-string data")

print("E2E_HASH_OK")
