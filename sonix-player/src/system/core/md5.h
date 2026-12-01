#ifndef MD5_H
#define MD5_H

#include <stddef.h>

// MD5, for two things: Last.fm signs its API calls with it, and the artwork
// cache names its files after the hash of the address. Neither needs it to
// resist an attacker -- MD5 has been broken for collisions for twenty years.
//
// Written here rather than taken from the libcrypto the device already carries
// (see tls.h) because it is a hundred and twenty dependency-free lines testable
// against the RFC 1321 vectors.
//
// Not to be used for anything that must withstand an attacker.

#define MD5_DIGEST_LEN 16
#define MD5_HEX_LEN 33 // 32 characters plus the terminator

void md5(const void *data, size_t len, unsigned char out[MD5_DIGEST_LEN]);

// The same, written as lower-case hex.

void md5_hex(const void *data, size_t len, char out[MD5_HEX_LEN]);

#endif /* MD5_H */
