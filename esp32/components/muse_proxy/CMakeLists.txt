# SOCKS5 proxy support for Muse's outbound connections. Always compiled (it is
# tiny), so both main/ (Link-only builds) and components/muse (full-UI builds)
# can use it without a CONFIG guard.
idf_component_register(
    SRCS "muse_proxy.c" "muse_socks5.c"
    INCLUDE_DIRS "."
    REQUIRES esp-tls tcp_transport
    PRIV_REQUIRES nvs_flash lwip pthread mbedtls
)
