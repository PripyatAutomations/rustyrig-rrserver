#include <assert.h>
#include <rrserver/password.policy.h>
int main(void) {
   assert(!rrserver_password_acceptable(NULL, "alice"));
   assert(!rrserver_password_acceptable("Short1!", "alice"));
   assert(!rrserver_password_acceptable("alllowercase12345", "alice"));
   assert(!rrserver_password_acceptable("AliceExcellent123!", "alice"));
   assert(!rrserver_password_acceptable("Excellent123!\n", "alice"));
   assert(rrserver_password_acceptable("Excellent123!", "alice"));
   assert(rrserver_password_acceptable("A much longer phrase 42!", "alice"));
   return 0;
}
