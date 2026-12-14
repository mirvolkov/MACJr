# sshd: an SSH-2 server of our own on the PSA crypto API of ESP-IDF's
# mbedTLS (curve25519-sha256, ecdsa-sha2-nistp256, aes-gcm, password
# login). A session runs the shell on a stream tty of its own (sshd.h).
idf_component_register(
  SRCS "sshd.c"
  INCLUDE_DIRS "."
  REQUIRES exec display keyboard db mbedtls esp_timer lwip
)
