/* Included first in every mbedTLS file Messer builds (-include): points
   mbedTLS at Messer's changes to its configuration. A header, so make needs
   no quoting that differs between cmd and sh. */
#define MBEDTLS_USER_CONFIG_FILE "messer_tls_config.h"
