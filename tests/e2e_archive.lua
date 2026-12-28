local archive = selenite.archive

assert(type(archive) == "table", "selenite.archive missing")
assert(type(archive.tar) == "table", "archive.tar missing")
assert(type(archive.zip) == "table", "archive.zip missing")
assert(type(archive.tar.write) == "function", "archive.tar.write missing")
assert(type(archive.tar.read) == "function", "archive.tar.read missing")
assert(type(archive.zip.write) == "function", "archive.zip.write missing")
assert(type(archive.zip.read) == "function", "archive.zip.read missing")

local payload = string.rep("archive payload\0\255", 500)
local entries = {
    { name = "dir/", directory = true, mode = 493, mtime = 1700000000 },
    { name = "dir/notes.txt", data = "hello archive", mode = 420, mtime = 1700000000 },
    { name = "dir/data.bin", data = payload, mode = 384, mtime = 1700000000 },
    { name = "empty.txt", data = "" },
}

local function verify_entries(decoded)
    assert(#decoded == #entries, "entry count")
    local map = {}
    for i = 1, #decoded do
        map[decoded[i].name] = decoded[i]
    end
    for i = 1, #entries do
        local expected = entries[i]
        local actual = map[expected.name]
        assert(actual ~= nil, "missing entry " .. expected.name)
        assert(actual.data == (expected.data or ""), "entry data " .. expected.name)
        assert(actual.size == #(expected.data or ""), "entry size " .. expected.name)
        assert(actual.directory == (expected.directory == true), "entry directory " .. expected.name)
        if expected.mode then
            assert(actual.mode == expected.mode, "entry mode " .. expected.name)
        end
        if expected.mtime then
            assert(math.abs(actual.mtime - expected.mtime) <= 2, "entry mtime " .. expected.name)
        end
    end
end

local function test_format(name, fmt)
    local data = assert(fmt.write(entries))
    assert(type(data) == "string" and #data > 0, name .. " write output")
    verify_entries(assert(fmt.read(data)))

    local limited, limit_err = fmt.read(data, { max_output_bytes = 16 })
    assert(limited == nil and limit_err.code == "too_large" and limit_err.module == "archive", name .. " output limit")

    local malformed, malformed_err = fmt.read("not an archive")
    assert(malformed == nil and malformed_err.code == "data_error" and malformed_err.module == "archive", name .. " malformed data")

    local empty_data = assert(fmt.write({}))
    local empty_entries = assert(fmt.read(empty_data))
    assert(#empty_entries == 0, name .. " empty archive")

    local bad_options, options_err = fmt.write(entries, "options")
    assert(bad_options == nil and options_err.code == "invalid_argument", name .. " invalid options")
    local bad_read_options, read_options_err = fmt.read(data, "options")
    assert(bad_read_options == nil and read_options_err.code == "invalid_argument", name .. " invalid read options")
end

test_format("tar", archive.tar)
test_format("zip", archive.zip)

local store_data = assert(archive.zip.write(entries, { compression = "store" }))
verify_entries(assert(archive.zip.read(store_data)))
if selenite.compression and selenite.compression.zlib then
    local deflate_data = assert(archive.zip.write(entries, { compression = "deflate", level = 6 }))
    assert(#deflate_data < #store_data, "zip deflate reduces size")
    verify_entries(assert(archive.zip.read(deflate_data)))
    local auto_data = assert(archive.zip.write(entries))
    verify_entries(assert(archive.zip.read(auto_data)))
else
    local unsupported, unsupported_err = archive.zip.write(entries, { compression = "deflate" })
    assert(unsupported == nil and unsupported_err.code == "unsupported", "zip deflate without zlib")
end

local long_name = string.rep("segment/", 14) .. "end.txt"
local long_entries = { { name = long_name, data = "long" } }
local tar_long = assert(archive.tar.write(long_entries))
local tar_long_read = assert(archive.tar.read(tar_long))
assert(#tar_long_read == 1 and tar_long_read[1].name == long_name, "tar long name")
local zip_long = assert(archive.zip.write(long_entries))
local zip_long_read = assert(archive.zip.read(zip_long))
assert(#zip_long_read == 1 and zip_long_read[1].name == long_name, "zip long name")

local too_long_name = string.rep("a/", 150) .. "file.txt"
local long_bad, long_err = archive.tar.write({ { name = too_long_name, data = "x" } })
assert(long_bad == nil and (long_err.code == "name_too_long" or long_err.code == "invalid_argument"), "tar name limit")

local invalid_entries = {
    { name = "../escape.txt", data = "x" },
    { name = "/absolute.txt", data = "x" },
    { name = "back\\slash.txt", data = "x" },
    { name = "drive:name.txt", data = "x" },
    { name = "dir//double.txt", data = "x" },
}
for i = 1, #invalid_entries do
    local bad, err = archive.tar.write({ invalid_entries[i] })
    assert(bad == nil and err.code == "invalid_argument", "tar invalid entry " .. i)
    bad, err = archive.zip.write({ invalid_entries[i] })
    assert(bad == nil and err.code == "invalid_argument", "zip invalid entry " .. i)
end

local dir_data_bad, dir_data_err = archive.zip.write({ { name = "dir/", data = "x" } })
assert(dir_data_bad == nil and dir_data_err.code == "invalid_argument", "zip directory data")
local duplicate_bad, duplicate_err = archive.tar.write({
    { name = "same.txt", data = "a" },
    { name = "same.txt", data = "b" },
})
assert(duplicate_bad == nil and duplicate_err.code == "invalid_argument", "duplicate entry name")
local level_bad, level_err = archive.zip.write(entries, { level = 99 })
assert(level_bad == nil and level_err.code == "invalid_argument", "zip invalid level")
local compression_bad, compression_err = archive.zip.write(entries, { compression = "weird" })
assert(compression_bad == nil and compression_err.code == "invalid_argument", "zip invalid compression")

print("E2E_ARCHIVE_OK")
