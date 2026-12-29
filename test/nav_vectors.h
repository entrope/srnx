/** nav_vectors.h - Navigation messages for tests.
 * Copyright 2026 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 *
 * These are the message words of SBF blocks that NOAA CORS station OHFH
 * recorded on 2025-04-10.  Each time is the end of the message.
 */

#if !defined(NAV_VECTORS_H_1b0c9f0e_33b7_4c39_9a5e_6a0d3f1f7c55)
#define NAV_VECTORS_H_1b0c9f0e_33b7_4c39_9a5e_6a0d3f1f7c55

#include "rinex/srnx_nav.h"

#define VECTOR_WEEK 2361

struct nav_vector
{
    int format;
    int block;          /* SBF block number */
    int n_words;
    int svid, source;   /* SBF numbers */
    const char *sv, *sig;
    unsigned int tow;   /* seconds */
    unsigned int word[57];
};

static const struct nav_vector nav_vectors[] = {
    { SRNX_NAV_LNAV, 4017, 10, 15, 0, "G15", "1C", 345702,
        { 0x22c1392a, 0x1c222a8c, 0x0e3f2489, 0x0f82c12b, 0x3c711430,
          0x3f63c22f, 0x12a422ab, 0x01d6e87b, 0x03900399, 0x15889f18 } },
    { SRNX_NAV_CNAV_L2C, 4018, 10, 15, 3, "G15", "2S", 345708,
        { 0x8b3ca708, 0x91272602, 0xf64901b4, 0xb8800184, 0x03dfdfff,
          0xbb3fa3ec, 0xe1584254, 0x6c1ce4cb, 0x9aa26951, 0x49700000 } },
    { SRNX_NAV_CNAV_L5, 4019, 10, 18, 4, "G18", "5I", 345702,
        { 0x8b48a708, 0x89272601, 0x7a4900eb, 0x74dfff7b, 0x82b70000,
          0x099d33d4, 0xe8101439, 0x37021eea, 0xacc40c0c, 0x0d800000 } },
    { SRNX_NAV_FNAV, 4022, 8, 84, 20, "E14", "5I", 345710,
        { 0x04e10d67, 0x6ff6ba1c, 0x7f9781f5, 0xad45845f, 0xe441f92a,
          0x72a8cc8a, 0xaaaaaa30, 0x32100000 } },
    { SRNX_NAV_INAV, 4023, 8, 84, 21, "E14", "7I", 345702,
        { 0x00955555, 0x55555555, 0x55555555, 0x54e56466, 0x40000000,
          0x000aaaaa, 0xa968bccf, 0xd0000000 } },
    { SRNX_NAV_SBAS_L1, 4020, 8, 135, 24, "S35", "1C", 345701,
        { 0x9a0edffc, 0x003ffdff, 0xfffdffff, 0xfdffdffc, 0x017fe000,
          0x7ff795b9, 0x797b965d, 0x75453440 } },
    { SRNX_NAV_SBAS_L5, 4021, 8, 131, 25, "S31", "5I", 345701,
        { 0x3faaaaaa, 0xaaaaaaaa, 0xaaaaaaaa, 0xaaaaaaaa, 0xaaaaaaaa,
          0xaaaaaaaa, 0xaaaaaaaa, 0xa514b940 } },
    { SRNX_NAV_GLO, 4026, 3, 42, 11, "R05", "2C", 345620,
        { 0x088c0059, 0x6528a157, 0x7e381000 } },
    { SRNX_NAV_BDS_D1, 4047, 10, 152, 28, "C12", "2I", 345704,
        { 0xe2415521, 0x9500e519, 0x4521ef80, 0x09e23a57, 0x760cb702,
          0xec8b63ed, 0x064d3f67, 0x8df1865c, 0x5405bbc4, 0x53100001 } },
    { SRNX_NAV_BCNAV1, 4218, 57, 161, 13, "C21", "1D", 345704,
        { 0x5743d822, 0x9f61dbb8, 0x4a1f6b00, 0x18192030, 0x0069d400,
          0x0484567a, 0x0002a85e, 0xc1431800, 0x757716f5, 0x52f9b62b,
          0x304ffbe5, 0x0006d62e, 0xc950096f, 0xff040034, 0x00725804,
          0xdd800189, 0xe0061790, 0x11207aef, 0xfd9fc000, 0x057fb07d,
          0x00a7f2e3, 0xd5e39924, 0xf407005e, 0x12860052, 0x3703ca4c,
          0xf3f7b97d, 0x5a989353, 0xe3078a54, 0x2b6364e6, 0x5c5186d5,
          0x2f2c5d13, 0x3ac6f9b3, 0xabc70543, 0x0e87f0e3, 0x12415547,
          0x2e32f265, 0x8a16af00, 0xcdaae99a, 0xee127726, 0x039caaf0,
          0x04000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
          0x00000000, 0x00000000, 0x008780fa, 0xbe155518, 0xe6b161d8,
          0xa8d0abed, 0x805b0c3f, 0x48114502, 0xb66d23ea, 0x6aba0461,
          0x00dc9742, 0xcd000000 } },
    { SRNX_NAV_BCNAV2, 4219, 18, 162, 14, "C22", "5D", 345701,
        { 0x58a70870, 0x7da0c064, 0x80c001f5, 0x800094a1, 0x5e6bfff0,
          0x59ae20e3, 0x0001837d, 0x3a080902, 0xcea7b1d6, 0xafe0640f,
          0x54b749ee, 0xbfc04d71, 0x4fdc97be, 0x6f47e299, 0x4f9f7bf0,
          0x1037771c, 0xf9e114db, 0x06aa0e4c } }
};

/* String 4 from a GLONASS satellite in slot 27 whose slot the receiver did
 * not know, with its SBF frequency number. */
static const struct nav_vector glo_string4 = {
    SRNX_NAV_GLO, 4026, 3, 62, 8, "R27", "1C", 345626,
    { 0x2058e1c0, 0x00000f07, 0x4b7f6000 }
};
#define GLO_STRING4_FREQ 3

#define N_VECTORS (sizeof nav_vectors / sizeof nav_vectors[0])

#endif /* !defined(NAV_VECTORS_H_1b0c9f0e_33b7_4c39_9a5e_6a0d3f1f7c55) */
