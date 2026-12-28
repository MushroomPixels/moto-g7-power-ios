/* SPDX-License-Identifier: MIT */
/*
 * csamp-host.c - host side of tools/metalsh/check-csamp.py: runs the driver's
 * constexpr sampler path (ocean_a5xx_emit.c: oa5_const_sampler,
 * oa5_sampler_words, oa5_border_entry) on cache records given in hex, and
 * tools/oceangpu/sweep-emit.c's inferred decoder on raw AIR words.
 *
 *   csamp-host rec HEX80 BCOLOR    one 40-byte struct osc_const_sampler
 *       -> "words D0 D1 D2 D3 border B border-hex(256)" or "error MSG"
 *   csamp-host sweep HEX16         one AIR i64
 *       -> "sweep S T R MAG MIN MIP UNNORM" or "sweep undecoded"
 *   csamp-host api MIN MAG MIP S T R ANISO CMP NORM BORDER LODMIN LODMAX BCOLOR
 *       an MTLSamplerDescriptor (m8core.c om_m8_sampler_init) -> "words ..." as rec
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ocean_a5xx_emit.h"
#include "../oceanmetal/m8core.h"
#include "../oceangpu/sweep-emit.h"

static int
hexbytes(const char *s, uint8_t *out, size_t n)
{
   if (strlen(s) != 2 * n)
      return -1;
   for (size_t i = 0; i < n; i++) {
      unsigned v;
      if (sscanf(s + 2 * i, "%2x", &v) != 1)
         return -1;
      out[i] = (uint8_t)v;
   }
   return 0;
}

static void
words(const struct oa5_sampler *s, unsigned bcolor)
{
   uint32_t d[4], dw[64];
   struct oa5_reloc rel[4];
   struct oa5_ring r;
   oa5_ring_init(&r, dw, 64, rel, 4);
   bool border = false;
   oa5_sampler_words(&r, s, bcolor, d, &border);
   if (r.error) {
      printf("error %s\n", r.msg);
      return;
   }
   uint8_t e[OA5_BORDER_COLOR_SIZE];
   oa5_border_entry(s, e);
   printf("words %08x %08x %08x %08x border %d ", d[0], d[1], d[2], d[3], border);
   for (unsigned i = 0; i < sizeof(e); i++)
      printf("%02x", e[i]);
   printf("\n");
}

int
main(int argc, char **argv)
{
   for (int i = 1; i < argc;) {
      if (!strcmp(argv[i], "rec") && i + 2 < argc) {
         struct osc_const_sampler cs;
         if (hexbytes(argv[i + 1], (uint8_t *)&cs, sizeof(cs))) {
            fprintf(stderr, "bad record %s\n", argv[i + 1]);
            return 2;
         }
         struct oa5_sampler s;
         char msg[192];
         if (oa5_const_sampler(&cs, &s, msg, sizeof(msg)))
            printf("error %s\n", msg);
         else
            words(&s, (unsigned)strtoul(argv[i + 2], NULL, 0));
         i += 3;
      } else if (!strcmp(argv[i], "sweep") && i + 1 < argc) {
         struct se_samp s;
         if (se_decode_csamp(strtoull(argv[i + 1], NULL, 16), &s))
            printf("sweep undecoded\n");
         else
            printf("sweep %u %u %u %u %u %u %u\n", s.s, s.t, s.r, s.magf, s.minf, s.mipf, s.unnorm);
         i += 2;
      } else if (!strcmp(argv[i], "api") && i + 13 < argc) {
         unsigned v[10];
         for (int k = 0; k < 10; k++)
            v[k] = (unsigned)strtoul(argv[i + 1 + k], NULL, 0);
         struct oa5_sampler s;
         om_m8_sampler_init(&s, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], (int)v[8], v[9],
                            strtof(argv[i + 11], NULL), strtof(argv[i + 12], NULL));
         words(&s, (unsigned)strtoul(argv[i + 13], NULL, 0));
         i += 14;
      } else {
         fprintf(stderr, "usage: csamp-host rec HEX80 BCOLOR | sweep HEX16 | api ... (at %s)\n", argv[i]);
         return 2;
      }
   }
   return 0;
}
