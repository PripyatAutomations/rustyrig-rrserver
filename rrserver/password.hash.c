// Private CLI for Debian first-install password provisioning.
// SPDX-License-Identifier: GPL-2.0-only
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <librustyaxe/core.h>
#include <librrprotocol/rrprotocol.h>
#include <librrprotocol/auth.h>

/* The macOS SDK does not expose glibc's explicit_bzero. Volatile byte
 * stores remain observable and cannot be optimized away, even with LTO.
 * Keep the system implementation everywhere it is available today. */
static void secure_scrub(void *buffer, size_t length) {
#ifdef __APPLE__
   volatile unsigned char *p = (volatile unsigned char *)buffer;
   while (length--) *p++ = 0;
#else
   explicit_bzero(buffer, length);
#endif
}

int main(void) {
   char password[257];
   size_t length = 0;
   int ch;
   while ((ch = getchar()) != EOF) {
      if (length >= sizeof(password) - 1) {
         secure_scrub(password, sizeof(password));
         fputs("Password too long\n", stderr);

         return EXIT_FAILURE;
      }
      password[length++] = (char)ch;
   }

   if (ferror(stdin) || !length || memchr(password, '\0', length)) {
      secure_scrub(password, sizeof(password));
      fputs("Invalid password input\n", stderr);

      return EXIT_FAILURE;
   }
   password[length] = '\0';
   char *encoded = auth_password_hash_argon2id(password);
   secure_scrub(password, sizeof(password));

   if (!encoded) {
      fputs("Argon2id password hashing failed\n", stderr);

      return EXIT_FAILURE;
   }
   puts(encoded);
   secure_scrub(encoded, strlen(encoded));
   free(encoded);

   return EXIT_SUCCESS;
}
