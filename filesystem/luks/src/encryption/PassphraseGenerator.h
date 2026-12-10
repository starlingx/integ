/*
 * Copyright (c) 2023,2026 Wind River Systems, Inc.
*
* SPDX-License-Identifier: Apache-2.0
*
 */

/**
  * @Header File
  * Passphrase Generator Header file.
  *
  */

#ifndef PASSPHRASE_GENERATOR_H
#define PASSPHRASE_GENERATOR_H

#include <cstdint>
#include <string>
#include <memory>

enum PassphraseMechanism {
    HWID_Firmware,          // legacy: SHA256(uuid + baseboard + chassis)
    HWID_SystemUUID,        // new: SHA256(system-uuid)
    SGX_EncryptedFile,
    TPM_EncryptedFile
};

// PassphraseGenerator abstract class
class PassphraseGenerator {
 public:
    virtual ~PassphraseGenerator() = default;
    virtual bool generatePassphrase(std::string &shaPhrase) = 0;
    virtual bool generateLegacyPassphrase(std::string &shaPhrase) {
        (void)shaPhrase;
        return false;
    }
};

// State of the luks-fs-mgr TPM NV index, as reported by tpm2_nvreadpublic.
enum class NvIndexState {
    Absent,   // not defined (TPM2 response code 0x18B)
    Ours,     // defined with the size and attributes luks-fs-mgr uses
    Foreign,  // defined by something else; must be left untouched
    Unknown   // the TPM could not be asked, or its answer could not be read;
              // the index must not be defined, removed or redefined
};

// TPM passphrase generator. The passphrase is stored in a TPM NV index
// under the owner hierarchy (see TpmConstants.h).
class TPMPassphraseGenerator : public PassphraseGenerator {
 public:
    bool generatePassphrase(std::string &shaPhrase) override;

    // TPM-specific operations
    bool detectTPM();
    bool unsealPassphrase(std::string &passphrase);
    bool sealPassphrase(const std::string &passphrase);
    bool removeNVIndex();
    // One tpm2_nvreadpublic call; see NvIndexState.
    NvIndexState checkNVIndex();

 private:
    bool runTpmCmd(const std::string &cmd, std::string &result,
                   int timeoutSecs);
    bool generateRandomBytes(std::string &bytes, int count);
    bool defineNVIndex();
    bool writeNVIndex(const std::string &data);
    bool readNVIndex(std::string &data);
    void clearSensitiveString(std::string &s);

    // Why the last TPM command failed (exit status and the tool's ERROR
    // line), for log messages. Never holds command output on success.
    std::string lastTpmError_;
    // TPM2 response code from the tool's "ERROR: Esys_<Function>(0x...)"
    // line of the last failed command; 0 if there was none.
    uint32_t lastTpmRc_ = 0;

    // Unit tests reach the private NV operations through this class.
    friend class TPMPassphraseGeneratorTestAccess;
};

// Overwrite the contents of a string holding a secret with zeros, in a way
// the compiler cannot optimise away, and empty it.
void clearSensitiveString(std::string &s);

// Run "cryptsetup <subcommand> <args> --key-file=-" with the passphrase
// written to the command's stdin, so the passphrase never appears on a
// command line (visible in the process list). Returns the cryptsetup exit
// code, or -1 if the command could not be started or ended abnormally.
int cryptsetupWithPassphrase(const std::string &subcommand,
                             const std::string &args,
                             const std::string &passphrase);

// Compute the HWID passphrase for a variant: HWID_SystemUUID is
// SHA256(system-uuid); HWID_Firmware is the legacy SHA256(system-uuid +
// baseboard-serial + chassis-serial), used only to open existing volumes.
bool generateHwidPassphrase(PassphraseMechanism variant,
                            std::string &passphrase);

// Fill bytes with exactly count random bytes read from /dev/urandom.
bool readRandomBytes(std::string &bytes, int count);

class PassphraseGeneratorFactory {
 public:
    static std::unique_ptr<PassphraseGenerator>
           createPassphraseGenerator(PassphraseMechanism mechanism);
};

#endif  // PASSPHRASE_GENERATOR_H
