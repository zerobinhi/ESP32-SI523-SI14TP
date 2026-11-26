idf_component_register(
    SRCS "main.c"
         "net/net_dns.c"
         "net/net_spiffs.c"
         "net/net_web_portal.c"
         "net/net_wifi.c"
    INCLUDE_DIRS "." "net"
)
