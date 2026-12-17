local socket, err = selenite.raw.tcp_connect("127.0.0.1", 9, { tls = true })
assert(socket == nil, "tcp_connect with tls must return nil without TLS support")
assert(err == "tls_unavailable", "expected tls_unavailable, got " .. tostring(err))

print("E2E_RAW_TLS_UNAVAILABLE_PASS")
