/***************************************************************************
 * Copyright (c) 2019 Amlogic, Inc. All rights reserved.
 *
 * This source code is subject to the terms and conditions defined in the
 * file 'LICENSE' which is part of this source code package.
 ***************************************************************************/

#ifndef _AM_CRYPT_H
#define _AM_CRYPT_H

#ifdef __cplusplus
extern "C"
{
#endif

/****************************************************************************
 * Function prototypes
 ***************************************************************************/

void *am_crypt_demo_open(const uint8_t *key, const uint8_t *iv, int key_bits);

int am_crypt_demo_close(void *cryptor);

int am_crypt_demo_crypt(void* cryptor, uint8_t* dst,
               const uint8_t *src, int *len, int decrypt);

int am_crypt_demo_set(void *cryptor, char *what, void *priv);

#ifdef __cplusplus
}
#endif

#endif

