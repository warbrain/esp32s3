idf_component_register(SRCS "main.c" "quic_client.c"
    PRIV_REQUIRES esp_event esp_hw_support esp_netif esp_timer esp_wifi log lwip ngtcp2 nvs_flash)

if(CMAKE_BUILD_EARLY_EXPANSION)
    return()
endif()

if(NOT EXISTS "${QUIC_PROBE_CA}")
    message(FATAL_ERROR "Set QUIC_PROBE_CA to the PEM certificate for the test listener")
endif()
configure_file("${QUIC_PROBE_CA}" "${CMAKE_CURRENT_BINARY_DIR}/probe_ca.pem" COPYONLY)
target_add_binary_data(${COMPONENT_LIB} "${CMAKE_CURRENT_BINARY_DIR}/probe_ca.pem" TEXT)
string(TIMESTAMP probe_epoch "%s" UTC)
target_compile_definitions(${COMPONENT_LIB} PRIVATE QUIC_PROBE_BUILD_EPOCH=${probe_epoch})
