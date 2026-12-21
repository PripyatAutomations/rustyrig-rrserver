//
// ws.chat.c
//    This is part of rustyrig-fw.
// https://github.com/pripyatautomations/rustyrig-fw
//
// Do not pay money for this, except donations to the project, if you wish to.
// The software is not for sale. It is freely available, always.
//
// Licensed under MIT license, if built without mongoose or GPL if built with.
#include <stddef.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include <string.h>
#include <time.h>
#include <librustyaxe/core.h>
#include <librrprotocol/rrprotocol.h>

// minimum reason length for kick/ban/etc
#define CHAT_MIN_REASON_LEN 10

extern time_t now;
extern bool dying, restarting;

// Send an error message to the user, informing them they lack the appropriate
// privileges in chat
bool ws_chat_err_noprivs(rrconn_t *cptr, const char *action) {
   if (!action || !cptr) {
      return false;
   }

   if (!cptr->user) {
      return false;
   }
   Log(LOG_INFO, "auth.command",
       "Denied privileged chat action=%s user=%s uid=%d; account lacks permission",
       action,cptr->chatname,cptr->user->uid);
   char msgbuf[HTTP_WS_MAX_MSG + 1];
   prepare_msg(msgbuf,sizeof(msgbuf),
      "Permission denied for '%s'. Ask the server administrator to grant the appropriate role.",action);
   dict *err_msg = dict_new();
   if (!err_msg) {
      Log(LOG_WARN,"auth.command",
          "Cannot send privilege-denied reply: allocation failure for action=%s",action);
      return false;
   }
   dict_add(err_msg, "msg.type", "error");
   dict_add(err_msg, "error.msg", msgbuf);
   dict_add_ulong(err_msg, "error.ts", now);

   ws_send_dict(NULL, cptr, err_msg, WEBSOCKET_OP_TEXT);
   dict_free(err_msg);

   return true;
}

bool ws_chat_error_need_reason(rrconn_t *cptr, const char *command) {
   if (!cptr || !command) {
      return false;
   }
   char msgbuf[HTTP_WS_MAX_MSG + 1];
   prepare_msg(msgbuf,sizeof(msgbuf),
       "A reason is required for '%s' (at least %d characters); supply a brief explanation and retry.",
       command,CHAT_MIN_REASON_LEN);
   Log(LOG_INFO,"auth.command",
       "Chat action requires a reason: action=%s user=%s",
       command,cptr->chatname[0] ? cptr->chatname : "(unknown)");
   dict *err_msg = dict_new();
   if (!err_msg) {
      Log(LOG_WARN,"auth.command",
          "Cannot send missing-reason reply: allocation failure for action=%s",command);
      return false;
   }
   dict_add(err_msg, "msg.type", "error");
   dict_add(err_msg, "error.msg", msgbuf);
   dict_add_ulong(err_msg, "error.ts", now);

   ws_send_dict(NULL, cptr, err_msg, WEBSOCKET_OP_TEXT);
   dict_free(err_msg);

   return true;
}
