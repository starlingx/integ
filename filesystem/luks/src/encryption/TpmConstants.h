/*
 * Copyright (c) 2026 Wind River Systems, Inc.
*
* SPDX-License-Identifier: Apache-2.0
*
 */

/**
  * @Header File
  * TPM constants used by the TPM passphrase generator.
  *
  */

#ifndef TPM_CONSTANTS_H
#define TPM_CONSTANTS_H

#include <cstdint>
#include <string>

// NV index that holds the LUKS passphrase (owner hierarchy)
static const uint32_t TPM_NV_INDEX = 0x01800001;
static const char* const TPM_NV_INDEX_STR = "0x01800001";

// Passphrase size in bytes
static const int TPM_PASSPHRASE_SIZE = 32;

// NV index allocation size in bytes
static const int TPM_NV_SIZE = 32;

// NV index attributes luks-fs-mgr defines: TPMA_NV_OWNERWRITE (bit 1) and
// TPMA_NV_OWNERREAD (bit 17), an ordinary index. The TPM sets
// TPMA_NV_WRITTEN (bit 29) after the first write; it is ignored when
// deciding whether an existing index is ours.
static const uint32_t TPM_NV_ATTRIBUTES = 0x00020002;
static const uint32_t TPM_NV_ATTR_WRITTEN = 0x20000000;
static const char* const TPM_NV_ATTRIBUTES_STR = "ownerread|ownerwrite";

// TPM2 response code tpm2_nvreadpublic gets when the NV index is not
// defined: TPM_RC_HANDLE (0x08B) for the first handle (TPM_RC_H + TPM_RC_1).
static const uint32_t TPM_RC_HANDLE_1 = 0x18B;

// TPM_RC_NV_DEFINED: tpm2_nvdefine on an index that is already defined.
// A format-zero code from the TPM, not an authorization failure.
static const uint32_t TPM_RC_NV_DEFINED = 0x14C;

// Format-one error numbers (bits 5:0) of the two owner-auth rejections,
// TPM_RC_BAD_AUTH (0x0A2) and TPM_RC_AUTH_FAIL (0x08E).
static const uint32_t TPM_RC_FMT1 = 0x080;
static const uint32_t TPM_RC_FMT1_ERROR_MASK = 0x03F;
static const uint32_t TPM_RC_BAD_AUTH_NUMBER = 0x022;
static const uint32_t TPM_RC_AUTH_FAIL_NUMBER = 0x00E;
// TSS layer (bits 23:16); 0 means the TPM itself produced the code.
static const uint32_t TSS2_RC_LAYER_MASK = 0x00FF0000;

// Timeouts and retries
static const int TPM_DETECT_TIMEOUT_SECS = 10;
static const int TPM_OP_TIMEOUT_SECS = 5;
static const int TPM_MAX_RETRIES = 3;
static const int TPM_RETRY_DELAY_SECS = 2;

// TCTI for the tpm2-abrmd resource manager
static const char* const TPM_TCTI = "tabrmd:";

// TPM device node. luks-fs-mgr checks it before any contact with the
// resource manager, so a host without a TPM never waits for it.
static const char* const TPM_DEVICE_NODE = "/dev/tpm0";

// How long a host recorded as "TPM" waits for the device node, and how
// often it polls. The wait makes no contact with the resource
// manager or the system bus. The value is to be tuned after boot-timing
// measurements.
static const int TPM_DEVICE_WAIT_SECS = 30;
static const int TPM_DEVICE_POLLS_PER_SEC = 2;

// Shared platform owner-auth file. Created by platform provisioning;
// luks-fs-mgr only reads it.
static const char* const TPM_OWNER_AUTH_FILE =
    "/etc/platform/.tpm_owner_auth";

// Read the shared platform owner auth from TPM_OWNER_AUTH_FILE. Never
// generates or changes it. Returns false when the file is absent,
// unreadable, empty, not a regular file or implausibly large; the caller
// decides what that means (fall back to HWID, or raise the owner-auth fault).
bool readPlatformOwnerAuth(std::string &auth);

// Same as readPlatformOwnerAuth() for an arbitrary path (used by tests).
bool readOwnerAuthFromFile(const std::string &path, std::string &auth);

#endif  // TPM_CONSTANTS_H
