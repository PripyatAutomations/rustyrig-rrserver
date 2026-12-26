// SPDX-License-Identifier: GPL-2.0-only
#ifndef RR_SERVER_SOCKET_COMPAT_H
#define RR_SERVER_SOCKET_COMPAT_H

#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

/* Linux offers atomic creation flags; Darwin needs fcntl afterwards.
 * Return -1 and close every newly created descriptor on setup failure. */
static inline int rr_server_socket_nonblock_cloexec(int family, int type, int protocol) {
#if defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
   return socket(family, type | SOCK_NONBLOCK | SOCK_CLOEXEC, protocol);
#else
   int fd = socket(family, type, protocol);
   if (fd < 0) {
      return -1;
   }
   int fd_flags = fcntl(fd, F_GETFD, 0);
   int io_flags = fcntl(fd, F_GETFL, 0);
   if (fd_flags < 0 || io_flags < 0 ||
       fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC) < 0 ||
       fcntl(fd, F_SETFL, io_flags | O_NONBLOCK) < 0) {
      int saved_errno = errno;
      close(fd);
      errno = saved_errno;
      return -1;
   }
   return fd;
#endif
}

static inline int rr_server_socketpair_cloexec(int family, int type, int protocol, int pair[2]) {
#if defined(SOCK_CLOEXEC)
   return socketpair(family, type | SOCK_CLOEXEC, protocol, pair);
#else
   pair[0] = pair[1] = -1;
   if (socketpair(family, type, protocol, pair) < 0) {
      return -1;
   }
   for (int i = 0; i < 2; i++) {
      int flags = fcntl(pair[i], F_GETFD, 0);
      if (flags < 0 || fcntl(pair[i], F_SETFD, flags | FD_CLOEXEC) < 0) {
         int saved_errno = errno;
         close(pair[0]);
         close(pair[1]);
         pair[0] = pair[1] = -1;
         errno = saved_errno;
         return -1;
      }
   }
   return 0;
#endif
}

#endif
