local compression = selenite.compression

assert(type(compression) == "table", "selenite.compression missing")

local payload = string.rep("selenite compression payload\0\255", 2000) .. "tail"
local empty = ""

local function round_trip(name, codec, default_level)
    local compressed = assert(codec.compress(payload, { level = default_level }))
    assert(type(compressed) == "string" and #compressed < #payload, name .. " compression size")
    local decompressed = assert(codec.decompress(compressed))
    assert(decompressed == payload, name .. " round trip")

    local empty_compressed = assert(codec.compress(empty))
    assert(assert(codec.decompress(empty_compressed)) == empty, name .. " empty round trip")

    local malformed, malformed_err = codec.decompress("this is not compressed data")
    assert(malformed == nil and malformed_err.module == "compression", name .. " malformed error module")
    assert(malformed_err.code == "data_error" or malformed_err.code == "invalid_argument", name .. " malformed error code")

    local truncated, truncated_err = codec.decompress(compressed:sub(1, math.max(1, math.floor(#compressed / 2))))
    assert(truncated == nil and truncated_err.code == "data_error", name .. " truncated input")

    local limited, limit_err = codec.decompress(compressed, { max_output_bytes = 16 })
    assert(limited == nil and limit_err.code == "too_large", name .. " output limit")

    local bad_level, level_err = codec.compress(payload, { level = 999 })
    assert(bad_level == nil and level_err.code == "invalid_argument", name .. " invalid level")

    local bad_data, data_err = codec.compress(123)
    assert(bad_data == nil and data_err.code == "invalid_argument", name .. " non-string data")

    local bad_options, options_err = codec.compress(payload, "options")
    assert(bad_options == nil and options_err.code == "invalid_argument", name .. " invalid options")
end

local count = 0
if compression.gzip then
    count = count + 1
    round_trip("gzip", compression.gzip, 6)
end
if compression.zlib then
    count = count + 1
    round_trip("zlib", compression.zlib, 6)
end
if compression.zstd then
    count = count + 1
    round_trip("zstd", compression.zstd, 3)
end
if compression.brotli then
    count = count + 1
    round_trip("brotli", compression.brotli, 4)
end
assert(count > 0, "no compression codecs enabled")

if compression.gzip and compression.zlib then
    local gzip_data = assert(compression.gzip.compress(payload))
    local wrong, wrong_err = compression.zlib.decompress(gzip_data)
    assert(wrong == nil and wrong_err.code == "data_error", "gzip rejected by zlib decoder")
    local zlib_data = assert(compression.zlib.compress(payload))
    wrong, wrong_err = compression.gzip.decompress(zlib_data)
    assert(wrong == nil and wrong_err.code == "data_error", "zlib rejected by gzip decoder")
end

print("E2E_COMPRESSION_OK")
