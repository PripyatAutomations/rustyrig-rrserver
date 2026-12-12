/* Server-side permanent password policy. Temporary bootstrap secrets are generated separately. */
#ifndef RRSERVER_PASSWORD_POLICY_H
#define RRSERVER_PASSWORD_POLICY_H
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <ctype.h>

/* Require length and character variety; never log or echo the candidate. */
static inline bool rrserver_password_acceptable(const char *password, const char *username) {
   if (!password) return false;
   size_t n = strnlen(password, 257);
   if (n < 12 || n > 256) return false;
   unsigned classes = 0;
   for (size_t i = 0; i < n; ++i) {
      unsigned char ch = (unsigned char)password[i];
      if (ch < 0x20 || ch == 0x7f) return false;
      if (ch >= 'a' && ch <= 'z') classes |= 1;
      else if (ch >= 'A' && ch <= 'Z') classes |= 2;
      else if (ch >= '0' && ch <= '9') classes |= 4;
      else classes |= 8;
   }
   if (__builtin_popcount(classes) < 3) return false;
   /* Do not accept a password containing the account name (ASCII case-insensitive). */
   if (username && strlen(username) >= 3) {
      size_t ulen = strlen(username);
      for (size_t i = 0; i + ulen <= n; ++i) {
         size_t j = 0;
         while (j < ulen && tolower((unsigned char)password[i+j]) == tolower((unsigned char)username[j])) ++j;
         if (j == ulen) return false;
      }
   }
   return true;
}
#endif
