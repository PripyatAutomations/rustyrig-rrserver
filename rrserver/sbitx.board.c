// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/sbitx.board.h>
#include <string.h>
#include <errno.h>
#ifdef __linux__
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>
#endif

rr_sbitx_board_t rr_sbitx_board_classify(rr_sbitx_probe_result_t result) {
   if (result == RR_SBITX_PROBE_PRESENT) {
      return RR_SBITX_BOARD_V2_PLUS;
   }
   if (result == RR_SBITX_PROBE_ABSENT) {
      return RR_SBITX_BOARD_DE;
   }
   return RR_SBITX_BOARD_UNSPECIFIED;
}

const char *rr_sbitx_board_name(rr_sbitx_board_t board) {
   switch (board) {
      case RR_SBITX_BOARD_DE:
         return "DE";
      case RR_SBITX_BOARD_V2:
      case RR_SBITX_BOARD_V2_PLUS:
         return "V2+";
      default:
         return "unknown";
   }
}

/* Stock sbitx reads four bytes at I2C address 0x08 to distinguish
 * DE from the subsequent family. Use a single read-only transaction;
 * no GPIO or radio-control state is changed by this probe. */
rr_sbitx_probe_result_t rr_sbitx_board_probe_i2c(const char *bus) {
#ifdef __linux__
   if (!bus || !*bus) {
      errno = EINVAL;
      return RR_SBITX_PROBE_ERROR;
   }
   int fd = open(bus, O_RDWR | O_CLOEXEC);
   if (fd < 0) {
      return RR_SBITX_PROBE_ERROR;
   }
   uint8_t reply[4] = {0};
   struct i2c_msg message = {
      .addr = 0x08,
      .flags = I2C_M_RD,
      .len = sizeof(reply),
      .buf = reply
   };
   struct i2c_rdwr_ioctl_data transaction = {
      .msgs = &message,
      .nmsgs = 1
   };
   int result = ioctl(fd, I2C_RDWR, &transaction);
   int saved = errno;
   close(fd);
   if (result == 1) {
      return RR_SBITX_PROBE_PRESENT;
   }
   if (result < 0 && (saved == ENXIO || saved == EREMOTEIO)) {
      return RR_SBITX_PROBE_ABSENT;
   }
   errno = result >= 0 ? EIO : saved;
   return RR_SBITX_PROBE_ERROR;
#else
   (void)bus;
   errno = ENOTSUP;
   return RR_SBITX_PROBE_ERROR;
#endif
}

bool rr_sbitx_lpf_for_frequency(uint32_t frequency_hz,
                                 rr_sbitx_lpf_t *output) {
   if (!output || frequency_hz < 3000000u ||
       frequency_hz >= 30000000u) {
      return false;
   }
   if (frequency_hz < 5500000u) {
      *output = RR_SBITX_LPF_D;
   } else if (frequency_hz < 10500000u) {
      *output = RR_SBITX_LPF_C;
   } else if (frequency_hz < 18500000u) {
      *output = RR_SBITX_LPF_B;
   } else {
      *output = RR_SBITX_LPF_A;
   }
   return true;
}

bool rr_sbitx_board_parse(const char *name, rr_sbitx_board_t *output) {
   if (!name || !output) {
      return false;
   }
   if (!strcmp(name, "v2+") || !strcmp(name, "v3") ||
       !strcmp(name, "v2plus")) {
      *output = RR_SBITX_BOARD_V2_PLUS;
      return true;
   }
   if (!strcmp(name, "v2")) {
      *output = RR_SBITX_BOARD_V2;
      return true;
   }
   if (!strcmp(name, "de")) {
      *output = RR_SBITX_BOARD_DE;
      return true;
   }
   return false;
}

unsigned rr_sbitx_relay_settle_ms(rr_sbitx_board_t board) {
   switch (board) {
      case RR_SBITX_BOARD_V2:
      case RR_SBITX_BOARD_V2_PLUS:
         return 20u;
      case RR_SBITX_BOARD_DE:
         return 2u;
      default:
         return 0u;
   }
}
