#pragma once

#include <stddef.h>

/* Probe a numeric endpoint using a trusted PEM and the certificate's DNS/IP SAN.
 * The caller initializes the network and sets the system clock before connecting. */
int quic_probe_exchange(const char *host, const char *port, const char *server_name,
                        const char *root_pem, size_t root_pem_len);
