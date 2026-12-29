/** rnx2srnx.h - The SRNX encoder in rnx2srnx.c, for use by other tools.
 * Copyright 2026 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 */

#if !defined(RNX2SRNX_H_5d1c3a52_7e0e_4a39_8a7b_0c6d0f5b9a11)
#define RNX2SRNX_H_5d1c3a52_7e0e_4a39_8a7b_0c6d0f5b9a11

#include "rinex/rinex_load.h"

#include <stddef.h>
#include <stdint.h>

/** aux_chunk is an auxiliary chunk to write. */
struct aux_chunk
{
    char fourcc[5];
    int whole;          /* nonzero if data is a whole chunk with its digest */
    uint64_t key;       /* for the ADIR entry */
    const char *data;   /* payload, or the whole chunk */
    size_t len;
};

/** Writes \a p_data, and any auxiliary chunks, as an SRNX file.
 *
 * \param[in] input_name Name to use in error messages.
 * \param[in,out] p_data Observations to write.  They are freed, even on
 *   failure.
 * \param[in] output_name Name of the output file, which must not exist.
 * \param[in] aux Auxiliary chunks to write.
 * \param[in] n_aux Number of elements in \a aux.
 * \returns Zero on success, or EXIT_FAILURE after reporting an error.
 */
int rnx2srnx(const char input_name[], struct rinex_data *p_data,
    const char output_name[], const struct aux_chunk *aux, int n_aux);

#endif /* !defined(RNX2SRNX_H_5d1c3a52_7e0e_4a39_8a7b_0c6d0f5b9a11) */
