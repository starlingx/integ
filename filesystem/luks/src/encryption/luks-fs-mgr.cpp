/*
 * Copyright (c) 2023-2026 Wind River Systems, Inc.
*
* SPDX-License-Identifier: Apache-2.0
*
 */
/**
  * @file
  * StarlingX Luks FileSystem Management Service
  *
  */
#include <json-c/json.h>
#include <signal.h>
#include <sys/inotify.h>
#include <syslog.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <libgen.h>
#include <unistd.h>
#include <libdaemon/daemon.h>
#include <iostream>
#include <string>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <ctime>
#include <type_traits>
#include <atomic>
#include <climits>
#include <stdexcept>
#include "PassphraseGenerator.h"
#include "TpmConstants.h"
#define CONTROLLER_0 "controller-0"
#define CONTROLLER_1 "controller-1"
#define BUFFER                1024
#define MAX_BUF_SIZE          4096
#define FAIL_FILE_WRITE       (11)
#define FAIL_PID_OPEN         (9)
#define K8_PROVIDER_FILE "encryption-provider.yaml"
#define PERIODIC_SYNC_INTERVAL_SECS 3600
#define PLATFORM_SIMPLEX_MODE "/etc/platform/simplex"
#define USM_UPGRADE_IN_PROGRESS "/etc/platform/.usm_upgrade_in_progress"

using namespace std;
// Global constants
const char *configFile = "/etc/luks-fs-mgr.d/luks_config.json";
const char *defaultDirectoryPath = "/var/luks/stx";
const char *defaultMountPath = "/var/luks/stx/luks_fs";
const char *createdConfigFile = "/etc/luks-fs-mgr.d/created_luks.json";
const char *stagingDirectoryPath = "/var/luks/stx/.clone_staging";
const char *luksControllerDataPath = "/var/luks/stx/luks_fs/controller/";
const char *pidFileName = "/var/run/luks-fs-mgr.pid";
// TPM selection inputs. Tests point these at temporary files and replace
// the pause between polls.
const char *tpmDeviceNode = TPM_DEVICE_NODE;
const char *ownerAuthFile = TPM_OWNER_AUTH_FILE;
int tpmDeviceWaitSecs = TPM_DEVICE_WAIT_SECS;
atomic<bool> exitFlag(false);
atomic<bool> removeLegacyKeyslotFlag(false);
// Define a struct to hold configuration variables
struct LuksConfig {
    const char *vaultFile;
    const char *vaultSize;
    const char *volName;
    const char *mountPath;
};
// Define a struct to hold configuration variables for created volume
struct CreatedLuksConfig {
    const char *vaultFile;
    const char *vaultSize;
    const char *volName;
    const char *mountPath;
    const char *passphraseType;
};
/* ***********************************************************************
 *
 * Name       : log
 *
 * Description: Defined to log info/error messages using the 'syslog' utility.
 *
 * ************************************************************************/
void log(const string &message, int logType) {
    openlog("luks-fs-mgr", LOG_PID | LOG_NDELAY, LOG_DAEMON);
    syslog(logType, "%s", message.c_str());
    closelog();
}
// A helper function for parsing passphraseType when ConfigType
// is CreatedLuksConfig
template <typename ConfigType>
typename enable_if<is_same<ConfigType, CreatedLuksConfig>::value, bool>::type
parsePassphraseType(ConfigType &config, json_object *passPhraseObj) {
    config.passphraseType = json_object_get_string(passPhraseObj);
    return true;
}
// A helper function for parsing passphraseType when ConfigType
// is LuksConfig
template <typename ConfigType>
typename enable_if<!is_same<ConfigType, CreatedLuksConfig>::value, bool>::type
parsePassphraseType(ConfigType &, json_object *) {
    // No-op when ConfigType is not CreatedLuksConfig
    return true;
}
/* ***********************************************************************
 *
 * Name       : parseJSONConfig
 *
 * Description: This function parses a JSON configuration file (luks_config.json)
 *              and extracts LUKS volume attributes, such as vault file,
 *              vault size, volume name, and mount path.
 *
 * ************************************************************************/
template <typename ConfigType>
bool parseJSONConfig(const char *configFile, ConfigType &config,
                     json_object **jsonConfig) {
    log("Parsing " + string(configFile), LOG_INFO);
    bool valid = true;
    *jsonConfig = json_object_from_file(configFile);
    if (*jsonConfig == nullptr) {
        log("Error opening or parsing config file", LOG_ERR);
        return false;
    }
    json_object *luksvolumes;
    if (!json_object_object_get_ex(*jsonConfig, "luksvolumes", &luksvolumes)) {
        log("Unable to get 'luksvolumes' array from JSON", LOG_ERR);
        return false;
    }
    if (!json_object_is_type(luksvolumes, json_type_array)) {
        log("'luksvolumes' is not an array", LOG_ERR);
        return false;
    }
    int numVolumes = json_object_array_length(luksvolumes);
    if (numVolumes == 0) {
        log("'luksvolumes' array is empty", LOG_ERR);
        return false;
    }
    json_object *volumeObj = json_object_array_get_idx(luksvolumes, 0);
    json_object *vaultFileObj = json_object_object_get(volumeObj, "VAULT_FILE");
    json_object *vaultSizeObj = json_object_object_get(volumeObj, "VAULT_SIZE");
    json_object *volNameObj = json_object_object_get(volumeObj, "VOL_NAME");
    json_object *mountPathObj = json_object_object_get(volumeObj, "MOUNT_PATH");
    json_object *passPhraseObj = json_object_object_get(volumeObj,
                                                             "PASSPHRASE_TYPE");
    if (!vaultFileObj || json_object_get_type(vaultFileObj)
                         != json_type_string) {
        log(" - 'VAULT_FILE' attribute is missing or not a string.", LOG_ERR);
        valid = false;
    }
    if (!vaultSizeObj || json_object_get_type(vaultSizeObj)
                         != json_type_string) {
        log(" - 'VAULT_SIZE' attribute is missing or not a string.", LOG_ERR);
        valid = false;
    }
    if (!volNameObj || json_object_get_type(volNameObj)
                       != json_type_string) {
        log(" - 'VOL_NAME' attribute is missing or not a string.", LOG_ERR);
        valid = false;
    }
    if (!mountPathObj || json_object_get_type(mountPathObj)
                         != json_type_string) {
        log(" - 'MOUNT_PATH' attribute is missing or not a string.", LOG_ERR);
        valid = false;
    }
    if (!valid) {
        log("Missing or invalid attributes in JSON configuration", LOG_ERR);
        return false;
    }
    config.vaultFile = json_object_get_string(vaultFileObj);
    config.vaultSize = json_object_get_string(vaultSizeObj);
    config.volName = json_object_get_string(volNameObj);
    config.mountPath = json_object_get_string(mountPathObj);
    parsePassphraseType(config, passPhraseObj);
    return true;
}
/* ***********************************************************************
 *
 * Name       : createDefaultDirectory
 *
 * Description: This function is to establish the directory structure required
 *              for mounting the LUKS-encrypted filesystem. It helps ensure
 *              that the specified directory path (defaultDirectoryPath) exists.
 *
 * ************************************************************************/
bool createDefaultDirectory(const char *defaultDirectoryPath) {
    if (access(defaultDirectoryPath, F_OK) == 0) {
        // Default directory already exists
        return true;
    } else {
        string mkdirCommand = "/usr/bin/mkdir -p " +
                                           string(defaultDirectoryPath);
        int status = system(mkdirCommand.c_str());
        // An exit status of zero indicates success, and a nonzero value
        // indicates failure.
        if (status != 0) {
            log("Error creating default mount directory: " +
                      string(defaultDirectoryPath), LOG_ERR);
            log("Create directory failed with status: " +
                      to_string(status), LOG_ERR);
            return false;
        }
        return true;
    }
}
/* ***********************************************************************
 *
 * Name       :  createDirectory
 *
 * Description:  This function is to ensure that a directory exists before
 *               creating a LUKS vault file within it. It handles the creation
 *               of both the specified directory and any parent directories
 *               if necessary.
 *
 * ************************************************************************/
bool createDirectory(const char *directoryPath) {
    if (access(directoryPath, F_OK) == 0) {
        // Directory already exists
        return true;
    } else {
        string vaultDirectory = directoryPath;
        size_t lastSlashPos = vaultDirectory.rfind('/');
        if (lastSlashPos != string::npos) {
            string directoryPath = vaultDirectory.substr(0, lastSlashPos);
            string mkdirCommand = "/usr/bin/mkdir -p " + directoryPath;
            int status = system(mkdirCommand.c_str());
            // An exit status of zero indicates success, and a nonzero value
            // indicates failure.
            if (status != 0) {
                log("Error creating directory for vault file: " +
                           string(directoryPath), LOG_ERR);
                log("Create directory failed with status: " +
                           to_string(status), LOG_ERR);
                return false;
            }
        }
        return true;
    }
}
/* ***********************************************************************
 *
 * Name       : checkVaultSize
 *
 * Description: This function is responsible for checking the vaultSize
 *
 * Note:       If the size is not specified or is invalid, it sets a default
 *             size of 256 megabytes. A value that has no number, a number
 *             too large for an int, or a G size that overflows when it is
 *             converted to megabytes is invalid; it is logged and the
 *             default is used, so the caller never sees an exception.
 *             If valid is given, it is set to false for such a value, so a
 *             caller can tell "no usable number" from the default size.
 *
 * ************************************************************************/
int checkVaultSize(const char *vaultSize, bool *valid) {
    int size = 256;
    if (valid)
        *valid = true;
    // Convert const char* to string
    string vaultSizeStr = vaultSize;
    // Find the first non-numeric character
    size_t firstNonNumeric = vaultSizeStr.find_first_not_of("0123456789");
    if (firstNonNumeric != string::npos) {
        // Extract the numeric portion and the suffix
        string sizeStr = vaultSizeStr.substr(0, firstNonNumeric);
        string suffix = vaultSizeStr.substr(firstNonNumeric);
        // Convert the extracted string to an integer. stoi() throws when
        // there is no digit (for example "G") or the number does not fit
        // in an int.
        bool validNumber = true;
        try {
            size = stoi(sizeStr);
        } catch (const std::exception &) {
            validNumber = false;
        }
        // Determine the multiplier based on the suffix
        if (!validNumber) {
            if (valid)
                *valid = false;
            log("Invalid vault file size provided: " + string(vaultSize) +
                ". Using default size for vault file creation.", LOG_WARNING);
            size = 256;
        } else if (suffix == "M") {
            // Megabytes
            size *= 1;
        } else if (suffix == "G" && size > INT_MAX / 1024) {
            if (valid)
                *valid = false;
            log("Vault file size too large: " + string(vaultSize) +
                ". Using default size for vault file creation.", LOG_WARNING);
            size = 256;
        } else if (suffix == "G") {
            // Gigabytes
            size *= 1024;
        } else {
            log("Invalid vault file size provided: " + string(vaultSize) +
                ". Using default size for vault file creation.", LOG_WARNING);
            // Set to the default size
            size = 256;
        }
        // Set a minimum size of 256MB
        if (size < 256) {
            log("Vault file size below default: The specified size is less"
                     " than the default size of 256MB. Using default size for"
                     " vault file creation.", LOG_INFO);
            // Set to the minimum default size
            size = 256;
        }
    } else {
        log("Invalid vault file size format: No size type found."
                  " Using default size of 256MB", LOG_INFO);
    }
    return size;
}
int checkVaultSize(const char *vaultSize) {
    return checkVaultSize(vaultSize, NULL);
}
/* ***********************************************************************
 *
 * Name       : createVaultFile
 *
 * Description: This function is responsible for creating a LUKS vault file
 *              with a specified size and a random key using the dd and
 *              cryptsetup utilities.
 *
 * ************************************************************************/
bool createVaultFile(const string &modifiedVaultFile, int vaultSize) {
    // Create the directory path if it doesn't exist
    if (!createDirectory(modifiedVaultFile.c_str())) {
        // Directory creation failed
        return false;
    }
    string command = "dd if=/dev/urandom of=" + string(modifiedVaultFile) +
                     " bs=1M count=" + to_string(vaultSize);
    int status = system(command.c_str());
    // An exit status of zero indicates success, and a nonzero value
    //  indicates failure.
    if (status == 0) {
        // Command executed successfully
        return true;
    } else {
        log("Error creating LUKS vault image file: " +
                   string(modifiedVaultFile), LOG_ERR);
        log("Command failed with return status: " +
                        to_string(status), LOG_ERR);
        return false;
    }
}
/* ***********************************************************************
 *
 * Name       : setupLUKSEncryption
 *
 * Description: This function is to secure the data within the vault file by
 *              encrypting it using LUKS encryption. It prepares the vault
 *              file for use as an encrypted volume.
 *
 * ************************************************************************/
bool setupLUKSEncryption(const string &modifiedVaultFile,
                         const string &passphrase) {
    log("Encrypting LUKS Volume", LOG_INFO);
    // The passphrase is piped to cryptsetup's stdin, never put on a
    // command line.
    int status = cryptsetupWithPassphrase("luksFormat",
                                          string(modifiedVaultFile),
                                          passphrase);
    // Cryptsetup returns 0 on success and a non-zero value on error.
    // Return codes on failure:
    // 1 wrong parameters, 2 no permission (badpassphrase),
    // 3 out of memory, 4 wrong device specified,
    // 5 device already exists or device is busy.
    if (status == 0) {
        // Command executed successfully
        return true;
    } else {
        // Command failed
        log("Error setting up LUKS encryption for vault file: " +
                         string(modifiedVaultFile), LOG_ERR);
        log("Command failed with return status: " +
                         to_string(status), LOG_ERR);
        return false;
    }
}
/* ***********************************************************************
 *
 * Name       : openLUKSVolume
 *
 * Description: This function is to make the encrypted data within the LUKS
 *              vault accessible as a device that can be used for file
 *              operations.
 *
 * ************************************************************************/
bool openLUKSVolume(const string &modifiedVaultFile, const char *volName,
                    const string &passphrase) {
    log("Unsealing LUKS Volume", LOG_INFO);
    int status = cryptsetupWithPassphrase("luksOpen",
                                          string(modifiedVaultFile) + " " +
                                          string(volName), passphrase);
    // Cryptsetup returns 0 on success and a non-zero value on error.
    // Return codes on failure:
    // 1 wrong parameters, 2 no permission (badpassphrase),
    // 3 out of memory, 4 wrong device specified,
    // 5 device already exists or device is busy.
    if (status == 0) {
        // Command executed successfully
        return true;
    } else {
        // Command failed
        log("Error opening LUKS volume for volume: " +
                           string(volName), LOG_ERR);
        log("Command failed with return status: " +
                           to_string(status), LOG_ERR);
        return false;
    }
}
/* ***********************************************************************
 *
 * Name       : openLUKSVolumeWithStatus
 *
 * Description: Opens a LUKS volume and returns the cryptsetup exit
 *              code, allowing callers to distinguish between passphrase
 *              mismatch (code 2) and other failures.
 *
 *              Return codes:
 *              0 = success
 *              1 = wrong parameters
 *              2 = no permission (bad passphrase / passphrase mismatch)
 *              3 = out of memory
 *              4 = wrong device specified (corrupted header)
 *              5 = device already exists or device is busy
 *
 * ************************************************************************/
int openLUKSVolumeWithStatus(const string &modifiedVaultFile,
                             const char *volName,
                             const string &passphrase) {
    // Returns the cryptsetup exit code, or -1 on abnormal termination
    // (signal, command not started).
    return cryptsetupWithPassphrase("luksOpen",
                                    string(modifiedVaultFile) + " " +
                                    string(volName), passphrase);
}
/* ***********************************************************************
 *
 * Name       : createFilesystem
 *
 * Description: This function is responsible for creating an Ext4 filesystem
 *              on a specified LUKS volume.
 *
 * ************************************************************************/
bool createFilesystem(const char *volName) {
    log("Creating EXT4 Filesystem", LOG_INFO);
    string mkfs_command = "mkfs.ext4 /dev/mapper/" + string(volName);
    // Execute the mkfs command and capture the return status
    int status = system(mkfs_command.c_str());
    // The exit status returned by mkfs is 0 on success and 1 on failure.
    if (status == 0) {
        // Command executed successfully
        return true;
    } else {
        // Command failed
        log("Error creating filesystem for volume: " +
                             string(volName), LOG_ERR);
        log("Command failed with return status: " +
                             to_string(status), LOG_ERR);
        return false;
    }
}
/* ***********************************************************************
 *
 * Name       : isMountPathValid
 *
 * Description: This function is to determine whether the provided mount path
 *              is within the expected directory structure or if it needs to
 *              be adjusted to a default mount path.
 *
 * ************************************************************************/
bool isMountPathValid(const char *mountPath, const char *defaultDirectoryPath) {
    // Check if the provided mount path starts with the default directory path
    if (strncmp(mountPath, defaultDirectoryPath,
                strlen(defaultDirectoryPath)) != 0) {
        return false;
    }
    return true;
}
/* ***********************************************************************
 *
 * Name       : mountFilesystem
 *
 * Description: This function is responsible for mounting the LUKS-encrypted
 *              filesystem to a specified or default mount path.
 *
 * ************************************************************************/
bool mountFilesystem(const char *volName, const char *mountPath,
                     const char *defaultDirectoryPath) {
    log("Mounting Filesystem", LOG_INFO);
    if (!isMountPathValid(mountPath, defaultDirectoryPath)) {
        log("Mount path is not valid, using default mount path.", LOG_INFO);
        mountPath = defaultMountPath;  // Use default mount path
    }
    string mkdir_command = "/usr/bin/mkdir -p " + string(mountPath);
    int status_check = system(mkdir_command.c_str());
    // An exit status of zero indicates success, and a nonzero value
    // indicates failure.
    if (status_check != 0) {
        log("Creation of mount path directory failed with return"
                  "status: " + to_string(status_check), LOG_ERR);
        return false;
    }
    string mount_command = "/usr/bin/mount /dev/mapper/" +
                            string(volName) + " " +
                            string(mountPath);
    int status = system(mount_command.c_str());
    // On success, zero is returned.  On error, -1 is returned, and
    // errno is set to indicate the error.
    if (status == 0) {
        log("Mounting filesystem successful.", LOG_INFO);
        return true;
    } else {
        log("Error mounting filesystem for volume: " +
                                string(volName), LOG_ERR);
        log("Mount command failed with return status: " +
                               to_string(status), LOG_ERR);
        return false;
     }
}
/* ***********************************************************************
 *
 * Name       : writeJSONToFile
 *
 * Description: This function writes a provided JSON object to a specified file
 *              It handles file opening, JSON-to-string conversion,
 *              error detection, and file closure, returning true on successful
 *              write and false on failure.
 *
 * ************************************************************************/
bool writeJSONToFile(const char *filePath, json_object *jsonObj) {
    log("Creating json config file", LOG_INFO);

    // Convert JSON object to a string first, before touching any file
    const char *jsonStr = json_object_to_json_string_ext(jsonObj,
                                        JSON_C_TO_STRING_PRETTY);
    if (jsonStr == nullptr || strlen(jsonStr) == 0) {
        log("Error converting JSON to string or string is empty.", LOG_ERR);
        return false;
    }

    // Use atomic write pattern: write to temp file, fsync, then rename
    string tmpPath = string(filePath) + ".XXXXXX";
    int fd = mkstemp(&tmpPath[0]);
    if (fd < 0) {
        log("Error creating temp file for writing JSON.", LOG_ERR);
        return false;
    }
    FILE *file = fdopen(fd, "w");
    if (file == nullptr) {
        log("Error opening temp file descriptor for writing.", LOG_ERR);
        close(fd);
        unlink(tmpPath.c_str());
        return false;
    }

    // Write the JSON string to the temp file
    int written = fprintf(file, "%s\n", jsonStr);
    if (written < 0) {
        log("Error writing JSON to temp file.", LOG_ERR);
        fclose(file);
        unlink(tmpPath.c_str());
        return false;
    }

    // Flush and sync to ensure data is on disk
    if (fflush(file) != 0) {
        log("Error flushing JSON temp file.", LOG_ERR);
        fclose(file);
        unlink(tmpPath.c_str());
        return false;
    }
    if (fsync(fileno(file)) != 0) {
        log("Error syncing JSON temp file to disk.", LOG_ERR);
        fclose(file);
        unlink(tmpPath.c_str());
        return false;
    }
    fclose(file);

    // Atomic rename: replaces target file only after data is safely on disk
    if (rename(tmpPath.c_str(), filePath) != 0) {
        log("Error renaming temp file to target: " +
            string(filePath), LOG_ERR);
        unlink(tmpPath.c_str());
        return false;
    }

    // Sync parent directory to ensure rename is persisted on disk
    char *pathCopy = strdup(filePath);
    char *parentDir = dirname(pathCopy);
    int dfd = open(parentDir, O_RDONLY | O_DIRECTORY);
    if (dfd >= 0) {
        fsync(dfd);
        close(dfd);
    }
    free(pathCopy);

    return true;
}
// The mechanism selected by the last passPhraseType() call.
PassphraseMechanism lastSelectedMechanism = HWID_SystemUUID;

/* ***********************************************************************
 *
 * Name       : getPassPhraseType
 *
 * Description: Returns the passphrase type string that matches the last
 *              selection made by passPhraseType(): "TPM" for the TPM
 *              mechanism, "HWID_V2" otherwise. Used when writing
 *              created_luks.json.
 *
 * ************************************************************************/
string getPassPhraseType() {
    return lastSelectedMechanism == TPM_EncryptedFile ? "TPM" : "HWID_V2";
}

/* ***********************************************************************
 *
 * Name       : defaultTpmWaitPause
 *
 * Description: One pause between polls for the TPM device node.
 *
 * ************************************************************************/
void defaultTpmWaitPause() {
    usleep(1000000 / TPM_DEVICE_POLLS_PER_SEC);
}

void (*tpmWaitPause)() = defaultTpmWaitPause;

/* ***********************************************************************
 *
 * Name       : tpmDeviceNodePresent
 *
 * Description: True if the TPM device node exists. Only the file system is
 *              asked; the TPM resource manager and the system bus are not
 *              contacted.
 *
 * ************************************************************************/
bool tpmDeviceNodePresent() {
    struct stat st;
    return stat(tpmDeviceNode, &st) == 0;
}

/* ***********************************************************************
 *
 * Name       : waitForTpmDeviceNode
 *
 * Description: Polls for the TPM device node for up to waitSecs seconds,
 *              TPM_DEVICE_POLLS_PER_SEC times per second, with no TPM or
 *              system bus contact.
 *
 * Returns    : true if the node is present, false if it is still absent
 *              after the wait or a stop request (SIGTERM) ended it.
 *
 * ************************************************************************/
bool waitForTpmDeviceNode(int waitSecs) {
    int polls = waitSecs * TPM_DEVICE_POLLS_PER_SEC;
    for (int i = 0; i <= polls; ++i) {
        if (tpmDeviceNodePresent())
            return true;
        // A stop request (SIGTERM) ends the wait at once.
        if (exitFlag.load())
            return false;
        if (i < polls)
            tpmWaitPause();
    }
    return false;
}

/* ***********************************************************************
 *
 * Name       : readRecordedPassphraseType
 *
 * Description: Reads PASSPHRASE_TYPE from created_luks.json into a string
 *              that stays valid after the JSON object is released.
 *
 * Returns    : The recorded type, or an empty string if there is no
 *              created_luks.json (no vault yet), it cannot be read, or it
 *              has no PASSPHRASE_TYPE.
 *
 * ************************************************************************/
string readRecordedPassphraseType() {
    struct stat st;
    if (stat(createdConfigFile, &st) != 0)
        return "";

    json_object *jsonConfig = nullptr;
    CreatedLuksConfig luksConfig;
    if (!parseJSONConfig(createdConfigFile, luksConfig, &jsonConfig)) {
        json_object_put(jsonConfig);
        log("Could not read PASSPHRASE_TYPE from " + string(createdConfigFile) +
            "; the host is treated as not yet on TPM", LOG_WARNING);
        return "";
    }
    string type = luksConfig.passphraseType ? luksConfig.passphraseType : "";
    json_object_put(jsonConfig);
    return type;
}

/* ***********************************************************************
 *
 * Name       : passPhraseType
 *
 * Description: Selects the passphrase mechanism for this boot.
 *
 *              The recorded PASSPHRASE_TYPE decides how the TPM is
 *              treated:
 *              - "TPM": the host is committed to the TPM and there is no
 *                HWID keyslot to fall back to. No detection is run and
 *                the type is not rewritten. If the device node is absent
 *                it is polled for up to tpmDeviceWaitSecs seconds with no
 *                TPM or bus contact; if it does not appear a LOG_CRIT
 *                message is logged and the function fails, with the vault
 *                left unopened and unchanged. Otherwise the TPM mechanism
 *                is selected and the unseal is left to the caller.
 *              - "HWID", "HWID_V2" or none (not yet on TPM): HWID_V2 is
 *                selected, unless all of these hold, which selects the
 *                TPM: the device node is present (checked first, so a
 *                host without a TPM waits for nothing and never contacts
 *                the resource manager); the owner-auth file is present
 *                and readable (required before any TPM use, so a host
 *                that platform provisioning has not reached never
 *                touches the TPM); and detectTPM() succeeds within its
 *                bound (the first connection starts tpm2-abrmd through
 *                its D-Bus activation file; the daemon does not call
 *                systemctl).
 *              - any other value: the TPM is not considered and HWID_V2
 *                is selected.
 *
 * Returns    : true with mechanism set, false if the host must not
 *              continue (a LOG_CRIT message has been logged).
 *
 * ************************************************************************/
bool passPhraseType(PassphraseMechanism &mechanism) {
    const string node = tpmDeviceNode;
    const string recorded = readRecordedPassphraseType();
    mechanism = HWID_SystemUUID;
    lastSelectedMechanism = mechanism;

    if (recorded == "TPM") {
        if (!tpmDeviceNodePresent()) {
            log("PASSPHRASE_TYPE is TPM and " + node + " is absent; waiting"
                " up to " + to_string(tpmDeviceWaitSecs) + " seconds for it"
                " (the TPM resource manager is not contacted)", LOG_WARNING);
            if (!waitForTpmDeviceNode(tpmDeviceWaitSecs)) {
                if (exitFlag.load()) {
                    log("Stop requested while waiting for " + node +
                        "; the LUKS-FS is left unchanged", LOG_INFO);
                    return false;
                }
                log("The TPM device node " + node + " did not appear within " +
                    to_string(tpmDeviceWaitSecs) + " seconds. This host's"
                    " LUKS-FS is protected by the TPM, so it cannot be"
                    " opened without it. The LUKS-FS is intact and has not"
                    " been changed. Check that the TPM is enabled in the"
                    " BIOS and that the TPM interface driver (tpm_tis or"
                    " tpm_crb) is loaded, then restart luks-fs-mgr.",
                    LOG_CRIT);
                return false;
            }
            log(node + " appeared", LOG_INFO);
        }
        mechanism = TPM_EncryptedFile;
        lastSelectedMechanism = mechanism;
        log("Selected the TPM passphrase: PASSPHRASE_TYPE is TPM", LOG_INFO);
        return true;
    }

    if (!recorded.empty() && recorded != "HWID" && recorded != "HWID_V2") {
        log("Unrecognized PASSPHRASE_TYPE \"" + recorded + "\"; the TPM is"
            " not considered. Selected the HWID_V2 passphrase", LOG_WARNING);
        return true;
    }

    if (!tpmDeviceNodePresent()) {
        log("Selected the HWID_V2 passphrase: " + node + " is absent, so the"
            " TPM is unavailable", LOG_INFO);
        return true;
    }

    // The owner-auth file is a precondition for any use of the TPM. Until
    // platform provisioning creates it, its absence is the normal state of
    // a host and is logged at LOG_INFO only. A file that exists but cannot
    // be used is reported at LOG_WARNING.
    struct stat authStat;
    if (stat(ownerAuthFile, &authStat) != 0 && errno == ENOENT) {
        log("Selected the HWID_V2 passphrase: the owner-auth file " +
            string(ownerAuthFile) + " is absent, so platform provisioning"
            " has not set up the TPM yet", LOG_INFO);
        return true;
    }
    string auth;
    bool authReadable = readOwnerAuthFromFile(ownerAuthFile, auth);
    clearSensitiveString(auth);
    if (!authReadable) {
        log("Selected the HWID_V2 passphrase: the owner-auth file " +
            string(ownerAuthFile) + " exists but cannot be used", LOG_WARNING);
        return true;
    }

    TPMPassphraseGenerator tpm;
    if (!tpm.detectTPM()) {
        log("Selected the HWID_V2 passphrase: the TPM resource manager did"
            " not respond", LOG_INFO);
        return true;
    }

    mechanism = TPM_EncryptedFile;
    lastSelectedMechanism = mechanism;
    log("Selected the TPM passphrase: " + node + " is present, the owner-auth"
        " file is readable and the TPM resource manager responded", LOG_INFO);
    return true;
}
/* ***********************************************************************
 *
 * Name       : unmountFilesystem
 *
 * Description: This function is responsible to umount filesystem at
 *              specified 'mountPath'.
 *
 * ************************************************************************/
bool unmountFilesystem(const char* mountPath) {
    log("Unmounting Filesystem", LOG_INFO);
    // Check if the filesystem is already unmounted
    string check_mount_command = "/usr/bin/mount | grep " + string(mountPath);
    if (system(check_mount_command.c_str()) == 0) {
        string umount_command = "/usr/bin/umount " + string(mountPath);
        if (system(umount_command.c_str()) != 0) {
            log("Error unmounting the filesystem.", LOG_ERR);
            return false;
        }
    } else {
        // The filesystem is already unmounted, no action needed
        log("Filesystem is already unmounted.", LOG_INFO);
    }
    return true;
}
/* ***********************************************************************
 *
 * Name       : increaseVaultSize
 *
 * Description: This function is resposible to increase the size of vaultfile
 *              to a given defaultSize in megabytes.
 *
 * ************************************************************************/
bool increaseVaultSize(const char* vaultFile, int defaultSize) {
    log("Increasing Vault file size", LOG_INFO);
    string increase_size_command = "/usr/bin/truncate -s " +
        to_string(defaultSize) + "M " + string(vaultFile);
    if (system(increase_size_command.c_str()) != 0) {
        log("Error increasing the size of the vault file.", LOG_ERR);
        return false;
    }
    return true;
}
/* ***********************************************************************
 *
 * Name       : resizeLUKSVolume
 *
 * Description: This function resizes a LUKS-encrypted
 *              volume specified by volName using the provided passphrase
 *
 * ************************************************************************/
bool resizeLUKSVolume(const char* volName, const char* passphrase) {
    log("Resizing LUKS Volume", LOG_INFO);
    if (cryptsetupWithPassphrase("resize", string(volName),
                                 string(passphrase)) != 0) {
        log("Error resizing the LUKS volume.", LOG_ERR);
        return false;
    }
    return true;
}
/* ***********************************************************************
 *
 * Name       : checkFilesystem
 *
 * Description: This function performs a filesystem check using e2fsck on a
 *              specified volume (volName).
 *
 * ************************************************************************/
bool checkFilesystem(const char* volName) {
    log("Checking Filesystem for errors", LOG_INFO);
    string e2fsck_command = "/usr/sbin/e2fsck -fy /dev/mapper/" +
        string(volName);
    int status = system(e2fsck_command.c_str());
    if ((status == 0) || (status == 2048)) {
        // Command executed successfully
        return true;
    } else {
        log("Error checking the filesystem.", LOG_ERR);
        return true;
    }
}
/* ***********************************************************************
 *
 * Name       : resizeFilesystem
 *
 * Description: This function resizes the filesystem on a specified
 *              volume (volName).
 *
 * ************************************************************************/
bool resizeFilesystem(const char* volName) {
    log("Resizing Filesystem", LOG_INFO);
    string resize_fs_command = "/usr/sbin/resize2fs /dev/mapper/" +
        string(volName);
    if (system(resize_fs_command.c_str()) != 0) {
        log("Error resizing the filesystem.", LOG_ERR);
        return false;
    }
    return true;
}
/* ***********************************************************************
 *
 * Name       : remountFilesystem
 *
 * Description: This function is used to remount a previously
 *              unmounted filesystem onto a specified mountPath
 *
 * ************************************************************************/
bool remountFilesystem(const char* volName, const char* mountPath) {
    log("Re-mounting Filesystem", LOG_INFO);
    string mount_command = "/usr/bin/mount /dev/mapper/" +
        string(volName) + " " + string(mountPath);
    if (system(mount_command.c_str()) != 0) {
        log("Error mounting the filesystem back.", LOG_ERR);
        return false;
    }
    return true;
}
/* ***********************************************************************
 *
 * Name       : resizeVault
 *
 * Description: This function function orchestrates the process of resizing
 *              a LUKS-encrypted vault file and its associated filesystem.
 *              It performs a sequence of steps, including unmounting the
 *              filesystem, increasing the vault size, checking the
 *              filesystem, resizing the LUKS volume, checking the filesystem
 *              again, resizing the filesystem, and remounting the filesystem.
 *
 * ************************************************************************/
bool resizeVault(const char* vaultFile,
                 int defaultSize,
                 const char* volName,
                 const char* mountPath,
                 const char* passphrase) {
    if (unmountFilesystem(mountPath) &&
        increaseVaultSize(vaultFile, defaultSize) &&
        checkFilesystem(volName) &&
        resizeLUKSVolume(volName, passphrase) &&
        checkFilesystem(volName) &&
        resizeFilesystem(volName) &&
        remountFilesystem(volName, mountPath)) {
        log("Resize successful for LUKS volume", LOG_INFO);
        return true;
    } else {
        log("Resize failed for LUKS Volume", LOG_ERR);
        return false;
    }
}
/* ***********************************************************************
 *
 * Name       : isSymlink
 *
 * Description: This function checks if file is symlink or not.
 *
 * ************************************************************************/
bool isSymlink(const char* path) {
    struct stat buf;
    if (lstat(path, &buf) != -1) {
        return S_ISLNK(buf.st_mode);
    }
    return false;
}
/* ***********************************************************************
 *
 * Name       : execCmd
 *
 * Description: This function execute command on shell and collect output.
 *
 * ************************************************************************/
int execCmd(const string &cmd, string &result) {
    const int MAX_BUF = 256;
    char buf[MAX_BUF];
    result = "";
    int cmdStatus;
    int errorCode = 0;

    FILE *fstream = popen(cmd.c_str(), "r");
    if (!fstream) {
        log("popen error for " + cmd +  " OS err no: "
             + to_string(errno), LOG_ERR);
        return 1;
    }

    if (fstream) {
        while (!feof(fstream)) {
            if (fgets(buf, MAX_BUF, fstream) != NULL)
                  result.append(buf);
        }
        cmdStatus = pclose(fstream);
    }
    if (!result.empty())
           result = result.substr(0, result.size() - 1);

    errorCode = WEXITSTATUS(cmdStatus);

    if (WIFEXITED(cmdStatus) && errorCode == 0) {
        return 0;
    }
    return errorCode;
}
/* ***********************************************************************
 *
 * Name       : syncLuksVolume
 *
 * Description: This function checks for active controller and pushes
 *              the LUKS volume files on to standby controller's LUKS
 *              volume.
 *
 * ************************************************************************/
void syncLuksVolume() {
    string output = "";
    string hostname = "";
    string logMsg = "";
    string standbyHostname = "";
    string facterActiveCmd = "FACTERLIB=/usr/share/puppet/modules/"
                             "platform/lib/facter/ facter | egrep \"active\"";
    string facterStandAloneCmd = "FACTERLIB=/usr/share/puppet/modules/"
                          "platform/lib/facter/ facter | egrep \"standalone\"";
    int isNotStandAlone = 0, isActive = 0;
    int maxRetries = 3;
    int retryDelay = 5;
    size_t strFound = 0;
    int rc = 0;
    try {
        // Get the hostname
        rc = execCmd("/usr/bin/hostname", hostname);
        if (rc != 0) {
            logMsg = "Command failed: Unable to retrieve hostname: Error code: "
                     +to_string(rc);
            log(logMsg, LOG_ERR);
            throw std::runtime_error("Command Hostname failed.");
        }
        // Check if controller is not standalone/simplex
        rc = execCmd(facterStandAloneCmd, output);
        if (rc != 0) {
            logMsg = "Command failed: Unable to fetch FACTER standalone. "
                     " Error code: "+to_string(rc);
            log(logMsg, LOG_ERR);
            throw std::runtime_error("Command: FACTER standalone failed.");
        }
        strFound = output.find("is_standalone_controller => false");
        if (strFound != string::npos) {
            isNotStandAlone = 1;
        }
        // Check if the controller is active
        // Use the FACTER to get the active status of controller
        rc = execCmd(facterActiveCmd, output);
        if (rc != 0) {
            logMsg = "Command failed: Unable to fetch active FACTER."
                     " Error code: " + to_string(rc);
            log(logMsg, LOG_ERR);
            throw std::runtime_error("Command: FACTER active failed.");
        }
        // Check if controller is active and then
        // rsync the changes to standby controller.
        strFound = output.find("is_controller_active => true");
        if (strFound != string::npos) {
            isActive = 1;
        }
        if (isActive && isNotStandAlone) {
            // Skip sync if a platform upgrade is in progress.
            // During upgrade, controllers run different software versions
            // and the LUKS vault may not yet be fully populated with
            // migrated data. Pushing an incomplete vault to the
            // peer with --delete would destroy properly migrated data.
            if (access(USM_UPGRADE_IN_PROGRESS, F_OK) == 0) {
                log("Skipping LUKS volume sync: platform upgrade in "
                    "progress (controller software versions do not match)",
                    LOG_INFO);
                return;
            }

            logMsg = "Active controller found is " + hostname;
            log(logMsg, LOG_INFO);
            // Check the name of standby controller
            if (strcmp(CONTROLLER_0, hostname.c_str()) == 0) {
                standbyHostname = CONTROLLER_1;
            } else {
                standbyHostname = CONTROLLER_0;
            }
            // Loop to retry rsyncing
            for (int attempt = 1; attempt <= maxRetries; ++attempt) {
                string rsyncCmd = "rsync -v -acv --delete "
                       "/var/luks/stx/luks_fs/controller/ rsync://";
                rsyncCmd.append(standbyHostname);
                rsyncCmd += "/luksdata/";
                rc = execCmd(rsyncCmd, output);
                if (rc != 0) {
                    logMsg = "rysnc failed: Command execution "
                        "failed: " + rsyncCmd + " Error code:"+to_string(rc);
                    log(logMsg, LOG_ERR);
                    if (attempt < maxRetries) {
                        log("Retrying...", LOG_INFO);
                        sleep(retryDelay);  // Wait for 5 secs
                        continue;  // Retry rsync
                    } else {
                        throw runtime_error("rsync failed after "
                                            "multiple retries");
                    }
                } else {
                    logMsg = "rysnc successful: " + rsyncCmd;
                    log(logMsg, LOG_INFO);
                    break;  // Exit on rysnc success
                }
            }  // Loop ends
        }
    } catch (const exception &ex) {
        string errorStr = "rsync failed, error: " + string(ex.what());
        log(errorStr, LOG_ERR);
    }
    return;
}
/* ***********************************************************************
 *
 * Name       : syncLuksVolumeChange
 *
 * Description: This function watches LUKS volume for any changes such as
 *              create/modify/delete and accordingly generates notification
 *              event and sync the luks volume with standby controller.
 *
 * ************************************************************************/
int syncLuksVolumeChange(const char* luksPath) {
    FILE *fp;
    char notifyWaitCmd[MAX_BUF_SIZE] = {0};
    char output[BUFFER] = {0};

    (void)snprintf(notifyWaitCmd, (MAX_BUF_SIZE - 1), "timeout 5s "
                      "inotifywait -m -r -e "
                      "create,modify,delete,attrib,move --format "
                      "'%%e %%w%%f' %s 2>/dev/null", luksPath);
    fp = popen(notifyWaitCmd, "r");
    if (fp == NULL) {
        log("Error opening inotifywait pipe", LOG_ERR);
        return 1;
    }
    // Read inotifywait output
    while (fgets(output, sizeof(output), fp) != NULL) {
        // Initiate rsync on change detected
        syncLuksVolume();
        break;
    }
    pclose(fp);
    return 0;
}
/* ***********************************************************************
 *
 * Name       : daemonCreatePidfile
 *
 * Description: Creates PID file and adds the pid.
 *
 * ************************************************************************/
int daemonCreatePidfile(void) {
    FILE * pid_file_stream  = NULL;
    string errorMessage = "";
    /* Create PID file */
    pid_t mypid = getpid();

    /* Check for another instance running by trying to open in read only mode.
     * If it opens then there "may" be another process running.
     * If it opens then read the pid and see if that pID exists.
     * If it does then this is a duplicate process so exit. */
    pid_file_stream = fopen(pidFileName, "r");
    if (pid_file_stream) {
        int   rc  = 0;
        pid_t pid = 0;
        char buffer[BUFFER];
        if (fgets(buffer, BUFFER, pid_file_stream) != NULL) {
            rc = sscanf(&buffer[0], "%d",  &pid);
            if (rc == 1) {
                rc = kill(pid, 0);
                if (rc == 0) {
                    errorMessage = "Refusing to start duplicate process pid: "
                         + to_string(pid);
                    log(errorMessage, LOG_ERR);
                    fclose(pid_file_stream);
                    exit(0);
                }
            }
        }
    }
    if (pid_file_stream)
        fclose(pid_file_stream);

    /* if we got here then we are ok to run */
    pid_file_stream = fopen(pidFileName, "w");
    if (pid_file_stream == NULL) {
        syslog(LOG_ERR, "Failed to open or create %s\n", pidFileName);
        return (FAIL_PID_OPEN);
    } else if (!fprintf(pid_file_stream, "%d", mypid)) {
        syslog(LOG_ERR, "Failed to write pid file for %s\n", pidFileName);
        fclose(pid_file_stream);
        return(FAIL_FILE_WRITE);
    }
    syslog(LOG_INFO, "opened and written PID file:(pid:%d) FileName: %s\n",
        mypid, pidFileName);

    fflush(pid_file_stream);
    fclose(pid_file_stream);
    return (0);
}
/* ***********************************************************************
 *
 * Name       : luksMgrSignalHandler
 *
 * Description: Signal handler to handle termination signals
 *
 * ************************************************************************/
void luksMgrSignalHandler(int signo) {
    if (signo == SIGTERM) {
        // Cleanup tasks and exit the daemon
        log("luks daemon: Received SIGTERM. Exiting", LOG_INFO);
        exitFlag.store(true);
    } else if (signo == SIGUSR1) {
        // Trigger legacy keyslot removal from the monitor loop
        log("luks daemon: Received SIGUSR1. "
            "Scheduling legacy keyslot removal.", LOG_INFO);
        removeLegacyKeyslotFlag.store(true);
    }
}
/* ***********************************************************************
 *
 * Name       : getSoftwareVersion
 *
 * Description: This function gets the current software version.
 *
* ************************************************************************/
string getSoftwareVersion() {
    string swVersionCmd = "grep 'SW_VERSION' /etc/build.info | "
                          "cut -d'=' -f2 | tr -d '\"'";
    string outResult;
    int rc = execCmd(swVersionCmd, outResult);
    if (rc != 0) {
        log("Command failed: "+ swVersionCmd + " Error code: "
            +to_string(rc), LOG_ERR);
        return "";
    }
    return outResult;
}
/* ***********************************************************************
 *
 * Name       : copyKubeProviderFile
 *
 * Description: This function creates "/controller/etc/kubernetes/" directory
 *              on the LUKS volume. Then it copies encryption-provider.yaml
 *              in the directory and creates symlink for
 *              /etc/kubernetes/encryption-provider.yaml file.
 *              encryption-provider.yaml is generated during bootstrap and
 *              copied to LUKS volume.
 *              This function is written specifically for the patch-back 
 *              and upgrade case to move encryption-provider.yaml to LUKS
 *              volume.
 *
 * ************************************************************************/
int copyKubeProviderFile(bool isController) {
    int rc = 0;
    // If not a controller node then return.
    if (isController == false) {
        return 0;
    }

    string luksKubernetesDirPath = string(luksControllerDataPath)
                                   + "etc/kubernetes/";
    string sourceFilePath = luksKubernetesDirPath + K8_PROVIDER_FILE;
    // Check if the encryption-provider.yaml file already exists on LUKS
    if (access(sourceFilePath.c_str(), F_OK) == 0) {
        log("encryption-provider.yaml file is already present on "
            "LUKS filesystem.", LOG_INFO);
        return 0;
    }

    // Create controller directory on luks volume if doesnt exist.
    // This directory is needed for syncing files between active-standby
    // controllers.
    // Note: Do not delete this directory in failure path of this function.
    // This is to avoid rsync failure in standby controller.
    string kubernetesDirCmd = "/usr/bin/mkdir -p " + luksKubernetesDirPath;
    string outResult;
    log("Creating dir:  "+kubernetesDirCmd, LOG_INFO);
    rc = execCmd(kubernetesDirCmd, outResult);
    if (rc != 0) {
        log("Command failed:  " + kubernetesDirCmd+" Error code: "
             +to_string(rc), LOG_ERR);
        return rc;
    }

    // Get the SW_Version from build.info
    string softwareVersion = getSoftwareVersion();
    if (softwareVersion.empty()) {
        log("Could not get software version from /etc/build.info", LOG_ERR);
        return 1;
    }
    // Verify if encryption-provider.yaml file exists.
    // If exists, then move to luks volume.
    string platformConfigPath = "/opt/platform/config/" +softwareVersion+
                                "/kubernetes/encryption-provider.yaml";
    if (access(platformConfigPath.c_str(), F_OK) == 0) {
        log("File: "+platformConfigPath+" exists.", LOG_INFO);

        // Copy the encryption-provider.yaml file to kubernetesFilePath
        string moveEncryptionFileCmd = "/usr/bin/mv " +
                           platformConfigPath + " " + luksKubernetesDirPath;
        log("Move File:  "+moveEncryptionFileCmd, LOG_INFO);
        rc = execCmd(moveEncryptionFileCmd, outResult);
        if (rc != 0) {
            log("Command failed:  " + moveEncryptionFileCmd +
                " Error code: " + to_string(rc), LOG_ERR);
            return rc;
        }
    }

    // Verify if /etc/kubernetes/encryption-provider.yaml file exists.
    // Note: access() does not detect symlink file.
    string encryptionFilePath = "/etc/kubernetes/encryption-provider.yaml";
    if (access(encryptionFilePath.c_str(), F_OK) == 0) {
        // If encrption-provider.yaml exists in luks volume, then
        // its already copied to luks volume from the
        // /opt/platform/config/${sftw_ver}/kubernetes
        if (access(sourceFilePath.c_str(), F_OK) != 0) {
            string moveEncryptFileCmd = "/usr/bin/mv " +
                   encryptionFilePath + " " + luksKubernetesDirPath;
            log("Move File:  "+moveEncryptFileCmd, LOG_INFO);
            rc = execCmd(moveEncryptFileCmd, outResult);
            if (rc != 0) {
                log("Command failed: " + moveEncryptFileCmd +
                    " Error code: " + to_string(rc), LOG_ERR);
                return rc;
            }
        } else {
            string delEncryptionFileCmd = "/usr/bin/rm -f " +
                   encryptionFilePath;
            log("Remove File:  "+delEncryptionFileCmd, LOG_INFO);
            rc = execCmd(delEncryptionFileCmd, outResult);
            if (rc != 0) {
                log("Command failed: " + delEncryptionFileCmd +
                    " Error code: " + to_string(rc), LOG_ERR);
                return rc;
            }
        }
     // Check if symlink exists at /etc/kubernetes/
     } else if (isSymlink(encryptionFilePath.c_str())) {
         log(encryptionFilePath + " already exists", LOG_INFO);
         return 0;
     }

     // Create symlink for encryption-provider.yaml file
     string symLinkCmd = "/usr/bin/ln -s " + sourceFilePath + " " +
                          encryptionFilePath;
     log("Creating symlink:  "+symLinkCmd, LOG_INFO);
     rc = execCmd(symLinkCmd, outResult);
     if (rc != 0) {
         log("Command failed: " + symLinkCmd + " Error code: "
              + to_string(rc), LOG_ERR);
         return rc;
     }
     return rc;
}
/* ***********************************************************************
 *
 * Name       : addPassphraseKeyslot
 *
 * Description: Adds the new passphrase to the LUKS volume as a new
 *              keyslot, authenticated by the legacy passphrase. This
 *              allows both old and new passphrases to unlock the vault
 *              during a transition period (rollback safety).
 *
 *              Uses cryptsetup luksAddKey to add the new passphrase
 *              while retaining the legacy keyslot.
 *
 * Returns:     true on success, false on failure.
 *
 * ************************************************************************/
bool addPassphraseKeyslot(const string &vaultFile,
                       const string &oldPass,
                       const string &newPass) {
    // cryptsetup luksAddKey syntax:
    //   cryptsetup luksAddKey <device> <new-keyfile>
    //       --key-file=<existing-keyfile>
    // The authenticating (existing) passphrase is piped via stdin using
    // "--key-file -", matching the pattern used elsewhere in this file
    // (setupLUKSEncryption/openLUKSVolume) so the secret never appears on
    // a command line. The new passphrase must be supplied as a positional
    // keyfile argument; cryptsetup may stat/seek a keyfile, so it must be
    // a regular file (a process-substitution pipe reports size 0 and can
    // be read empty/truncated). Write it to a private temp file.
    string newKeyPath = string(defaultDirectoryPath) +
                        "/.new_keyslot.XXXXXX";
    int fd = mkstemp(&newKeyPath[0]);
    if (fd < 0) {
        log("addPassphraseKeyslot: Error creating temp key file.", LOG_ERR);
        return false;
    }
    if (fchmod(fd, S_IRUSR | S_IWUSR) != 0) {
        log("addPassphraseKeyslot: Error setting temp key file mode.",
            LOG_ERR);
        close(fd);
        unlink(newKeyPath.c_str());
        return false;
    }
    ssize_t toWrite = static_cast<ssize_t>(newPass.size());
    if (write(fd, newPass.data(), newPass.size()) != toWrite) {
        log("addPassphraseKeyslot: Error writing temp key file.", LOG_ERR);
        close(fd);
        unlink(newKeyPath.c_str());
        return false;
    }
    close(fd);

    // Authenticate with the existing passphrase via stdin ("--key-file=-").
    int status = cryptsetupWithPassphrase("luksAddKey",
                                          vaultFile + " " + newKeyPath,
                                          oldPass);

    unlink(newKeyPath.c_str());

    if (status == 0) {
        log("Successfully added new passphrase keyslot.", LOG_INFO);
        return true;
    }

    log("Failed to add new passphrase keyslot. cryptsetup exit code: " +
        to_string(status), LOG_ERR);
    return false;
}
/* ***********************************************************************
 *
 * Name       : updateCreatedLuksJson
 *
 * Description: Updates the PASSPHRASE_TYPE field in created_luks.json
 *              to reflect a completed passphrase migration. Reads the
 *              existing object, updates the field in place, and writes it
 *              back via writeJSONToFile. Mutating in place (rather than
 *              rebuilding the object) keeps a single write path shared with
 *              markLegacyKeyslotRemoved() and preserves any other fields
 *              present (e.g. LEGACY_KEYSLOT_REMOVED).
 *
 * ************************************************************************/
bool updateCreatedLuksJson(const string &newType) {
    json_object *jsonConfig = json_object_from_file(createdConfigFile);
    if (!jsonConfig) {
        log("Failed to parse created_luks.json for migration update.",
            LOG_ERR);
        return false;
    }

    json_object *luksvolumes;
    if (!json_object_object_get_ex(jsonConfig, "luksvolumes", &luksvolumes) ||
        !json_object_is_type(luksvolumes, json_type_array) ||
        json_object_array_length(luksvolumes) == 0) {
        log("created_luks.json missing 'luksvolumes' array.", LOG_ERR);
        json_object_put(jsonConfig);
        return false;
    }

    json_object *volumeObj = json_object_array_get_idx(luksvolumes, 0);
    json_object_object_add(volumeObj, "PASSPHRASE_TYPE",
                           json_object_new_string(newType.c_str()));

    bool success = writeJSONToFile(createdConfigFile, jsonConfig);
    if (!success) {
        log("Error writing updated created_luks.json after migration.",
            LOG_ERR);
    }
    json_object_put(jsonConfig);
    return success;
}
/* ***********************************************************************
 *
 * Name       : isLegacyKeyslotRemoved
 *
 * Description: Checks if created_luks.json has LEGACY_KEYSLOT_REMOVED
 *              set to true. Used to avoid redundant luksRemoveKey calls
 *              on every boot.
 *
 * Returns:     true if the field exists and is true, false otherwise.
 *
 * ************************************************************************/
bool isLegacyKeyslotRemoved() {
    json_object *jsonConfig = json_object_from_file(createdConfigFile);
    if (!jsonConfig) {
        return false;
    }

    json_object *luksvolumes;
    if (!json_object_object_get_ex(jsonConfig, "luksvolumes", &luksvolumes) ||
        !json_object_is_type(luksvolumes, json_type_array) ||
        json_object_array_length(luksvolumes) == 0) {
        json_object_put(jsonConfig);
        return false;
    }

    json_object *volumeObj = json_object_array_get_idx(luksvolumes, 0);
    json_object *removedObj = json_object_object_get(
        volumeObj, "LEGACY_KEYSLOT_REMOVED");

    bool removed = (removedObj &&
                    json_object_get_type(removedObj) == json_type_boolean &&
                    json_object_get_boolean(removedObj));
    json_object_put(jsonConfig);
    return removed;
}
/* ***********************************************************************
 *
 * Name       : markLegacyKeyslotRemoved
 *
 * Description: Sets LEGACY_KEYSLOT_REMOVED to true in created_luks.json.
 *              Called after successful keyslot removal so we don't retry
 *              on subsequent boots.
 *
 * Returns:     true on success, false on failure.
 *
 * ************************************************************************/
bool markLegacyKeyslotRemoved() {
    json_object *jsonConfig = json_object_from_file(createdConfigFile);
    if (!jsonConfig) {
        log("markLegacyKeyslotRemoved: Cannot read created_luks.json.",
            LOG_WARNING);
        return false;
    }

    json_object *luksvolumes;
    if (!json_object_object_get_ex(jsonConfig, "luksvolumes", &luksvolumes) ||
        !json_object_is_type(luksvolumes, json_type_array) ||
        json_object_array_length(luksvolumes) == 0) {
        json_object_put(jsonConfig);
        return false;
    }

    json_object *volumeObj = json_object_array_get_idx(luksvolumes, 0);
    json_object_object_add(volumeObj, "LEGACY_KEYSLOT_REMOVED",
                           json_object_new_boolean(1));

    bool success = writeJSONToFile(createdConfigFile, jsonConfig);
    json_object_put(jsonConfig);

    if (success) {
        log("Marked LEGACY_KEYSLOT_REMOVED in created_luks.json.",
            LOG_INFO);
    } else {
        log("Failed to write LEGACY_KEYSLOT_REMOVED.", LOG_WARNING);
    }
    return success;
}
/* ***********************************************************************
 *
 * Name       : removeLegacyKeyslot
 *
 * Description: Removes the legacy LUKS passphrase keyslot from the vault.
 *              Called after the vault is open and mounted, when no upgrade
 *              is in progress (rollback no longer possible).
 *
 *              The legacy keyslot (SHA256 of uuid + baseboard + chassis)
 *              is retained during upgrade to allow rollback to the old
 *              release. Once the upgrade is committed (the flag file
 *              /etc/platform/.usm_upgrade_in_progress is removed by the
 *              software agent on deploy delete), this function removes it.
 *
 *              Gracefully handles cases where:
 *              - The legacy passphrase doesn't match any keyslot
 *                (hardware already swapped — orphaned slot is harmless)
 *              - The generator fails (logs and returns)
 *
 * Returns:     void (best-effort, non-fatal)
 *
 * ************************************************************************/
void removeLegacyKeyslot(const string &vaultFile,
                         PassphraseGenerator *generator) {
    string legacyPassphrase;
    if (!generator->generateLegacyPassphrase(legacyPassphrase)) {
        log("removeLegacyKeyslot: Could not generate legacy passphrase. "
            "Skipping keyslot removal.", LOG_WARNING);
        return;
    }

    // Use cryptsetup luksRemoveKey which finds and removes the keyslot
    // matching the provided passphrase. The passphrase is piped via stdin
    // ("--key-file=-") so it never appears on a command line, matching the
    // pattern used elsewhere in this file.
    int exitCode = cryptsetupWithPassphrase("luksRemoveKey", vaultFile,
                                            legacyPassphrase);

    if (exitCode >= 0) {
        if (exitCode == 0) {
            log("Legacy LUKS keyslot removed successfully.", LOG_INFO);
            markLegacyKeyslotRemoved();
        } else if (exitCode == 2) {
            // No matching key found — already removed or hardware changed.
            log("No matching legacy keyslot found (may already be "
                "removed or hardware changed). Skipping.", LOG_INFO);
            markLegacyKeyslotRemoved();
        } else {
            log("cryptsetup luksRemoveKey failed with exit code " +
                to_string(exitCode) + ". Legacy keyslot retained.",
                LOG_WARNING);
        }
    } else {
        log("cryptsetup luksRemoveKey terminated abnormally. "
            "Legacy keyslot retained.", LOG_WARNING);
    }
}
/* ***********************************************************************
 *
 * Name       : tryRemoveLegacyKeyslot
 *
 * Description: Checks preconditions and removes the legacy keyslot if
 *              appropriate. Consolidates the guard logic (already removed,
 *              type check, vault file) into a single entry point.
 *
 *              Called from:
 *              - main (on boot, if no upgrade in progress)
 *              - monitorLUKSVolume (on SIGUSR1 signal)
 *
 * ************************************************************************/
void tryRemoveLegacyKeyslot(PassphraseGenerator *generator) {
    if (access(USM_UPGRADE_IN_PROGRESS, F_OK) == 0) {
        return;
    }
    if (isLegacyKeyslotRemoved()) {
        return;
    }

    json_object *jsonConfig;
    CreatedLuksConfig luksConfig;
    if (!parseJSONConfig(createdConfigFile, luksConfig, &jsonConfig)) {
        json_object_put(jsonConfig);
        return;
    }

    string type = luksConfig.passphraseType ?
                  luksConfig.passphraseType : "";
    string vaultFile = luksConfig.vaultFile ?
                       luksConfig.vaultFile : "";
    json_object_put(jsonConfig);

    if (type == "HWID_V2" && !vaultFile.empty()) {
        log("Attempting legacy keyslot removal.", LOG_INFO);
        removeLegacyKeyslot(vaultFile, generator);
    }
}
/* ***********************************************************************
 *
 * Name       : attemptPassphraseMigration
 *
 * Description: Opens the vault, tolerating a mismatch between the recorded
 *              PASSPHRASE_TYPE and the actual keyslots. Serves both the
 *              "HWID" forward migration and the "HWID_V2" metadata/keyslot
 *              mismatch.
 *
 *              1. Try the new passphrase (a healthy vault opens here).
 *              2. On rc=2 (bad passphrase), try the legacy passphrase.
 *                 A non-rc=2 error is not a mismatch -> return false.
 *              3. If legacy opens it, add the new keyslot and update JSON.
 *                 The legacy keyslot is retained (removal stays gated on
 *                 .usm_upgrade_in_progress elsewhere).
 *              4. If both fail: return false (recoverVault handles it).
 *
 * Returns:     true if vault is opened (either directly or after
 *              migration), false on failure.
 *
 * ************************************************************************/
bool attemptPassphraseMigration(const string &vaultFile,
                                const char *volName,
                                const char *mountPath,
                                const string &newPassphrase,
                                PassphraseGenerator *generator) {
    const int CRYPTSETUP_BAD_PASSPHRASE = 2;

    // Step 1: Try the new passphrase first (maybe already migrated
    // from a previous boot that didn't update the JSON)
    int rc = openLUKSVolumeWithStatus(vaultFile, volName, newPassphrase);
    if (rc == 0) {
        log("Vault opened with new passphrase. Migration may already "
            "be complete. Updating metadata.", LOG_INFO);
        string newType = getPassPhraseType();
        updateCreatedLuksJson(newType);
        if (!mountFilesystem(volName, mountPath, defaultDirectoryPath)) {
            log("Mount failed after opening with new passphrase.",
                LOG_ERR);
            return false;
        }
        return true;
    }

    // Step 2: New passphrase didn't work. If it's not a passphrase
    // mismatch, this is a different error (I/O, corrupt header).
    if (rc != CRYPTSETUP_BAD_PASSPHRASE) {
        log("Vault open failed with exit code " + to_string(rc) +
            " (not a passphrase mismatch). Cannot migrate.", LOG_ERR);
        return false;
    }

    // Step 3: Generate the legacy passphrase and try it
    log("New passphrase failed (code 2). Attempting legacy passphrase "
        "for migration.", LOG_INFO);

    string legacyPassphrase;
    if (!generator->generateLegacyPassphrase(legacyPassphrase)) {
        log("Failed to generate legacy passphrase.", LOG_ERR);
        return false;
    }

    rc = openLUKSVolumeWithStatus(vaultFile, volName, legacyPassphrase);
    if (rc != 0) {
        log("Legacy passphrase also failed (exit code " +
            to_string(rc) + "). Cannot open vault.", LOG_ERR);
        return false;
    }

    log("Vault opened with legacy passphrase. Performing migration.",
        LOG_INFO);

    // Step 4: Vault is open. Add new passphrase keyslot.
    if (addPassphraseKeyslot(vaultFile, legacyPassphrase, newPassphrase)) {
        string newType = getPassPhraseType();
        if (updateCreatedLuksJson(newType)) {
            log("Passphrase migration completed successfully. "
                "Type updated to: " + newType, LOG_INFO);
        } else {
            log("Warning: Migration keyslot added but JSON update "
                "failed. Will retry on next boot.", LOG_WARNING);
        }
    } else {
        log("Warning: Failed to add new passphrase keyslot. "
            "Vault remains accessible with legacy passphrase. "
            "Migration will be retried on next boot.", LOG_WARNING);
    }

    // Mount the filesystem (vault is already open)
    if (!mountFilesystem(volName, mountPath, defaultDirectoryPath)) {
        log("Mount failed after migration.", LOG_ERR);
        return false;
    }
    return true;
}
/* ***********************************************************************
 *
 * Name       : handleLegacyPassphraseMigration
 *
 * Description: Opens the vault when created_luks.json and the LUKS header
 *              disagree on the valid passphrase, then delegates to
 *              attemptPassphraseMigration.
 *
 *              1. "HWID": forward migration to the HWID_V2 scheme.
 *              2. "HWID_V2" but the vault has only the legacy keyslot: a
 *                 metadata/keyslot mismatch. A USM snapshot rollback reverts
 *                 var-lv
 *                 (luks_volume.img -> legacy-only keyslot) but not
 *                 created_luks.json (ostree /etc), so the normal flow tries
 *                 only HWID_V2, gets rc=2, and wedges the node.
 *
 *              Rollback-safe: keyslots change only if the legacy passphrase
 *              actually opens the vault, and the legacy slot is never
 *              removed here.
 *
 * Returns:     true if the vault is open and mounted, false to fall through
 *              to the normal flow. On success, outVolName is set to the
 *              volume name parsed from created_luks.json so the caller can
 *              hand it to monitorLUKSVolume (which needs a non-empty volume
 *              name for its cryptsetup status check).
 *
 * ************************************************************************/
bool handleLegacyPassphraseMigration(const string &passphrase,
                                     PassphraseGenerator *generator,
                                     string &outVolName) {
    json_object *jsonConfig;
    CreatedLuksConfig luksConfig;
    if (!parseJSONConfig(createdConfigFile, luksConfig, &jsonConfig)) {
        json_object_put(jsonConfig);
        return false;
    }

    string existingType = luksConfig.passphraseType ?
                          luksConfig.passphraseType : "";
    string vaultFile = luksConfig.vaultFile ?
                       luksConfig.vaultFile : "";
    string volName = luksConfig.volName ?
                     luksConfig.volName : "";
    string mountPath = luksConfig.mountPath ?
                       luksConfig.mountPath : "";
    json_object_put(jsonConfig);

    // Recognized HWID schemes only; any other type falls through unchanged.
    if (existingType != "HWID" && existingType != "HWID_V2") {
        return false;
    }

    if (existingType == "HWID") {
        log("Legacy HWID passphrase detected. Attempting "
            "migration to new passphrase scheme.", LOG_INFO);
    } else {
        log("HWID_V2 recorded; verifying the vault opens with the new "
            "passphrase, with legacy fallback for a possible snapshot "
            "rollback metadata/keyslot mismatch.", LOG_INFO);
    }

    if (attemptPassphraseMigration(vaultFile, volName.c_str(),
                                   mountPath.c_str(), passphrase,
                                   generator)) {
        // Hand the volume name back so main() can monitor it. Without
        // this, main() skips handleResize()/initialVolCreate() on the
        // migration-success path and monitorLUKSVolume() receives an
        // empty name, fails its "cryptsetup status" check, exits, and
        // pmon reboot-loops the host.
        outVolName = volName;
        return true;
    }

    log("Passphrase open/migration did not complete. Falling through "
        "to normal flow.", LOG_WARNING);
    return false;
}
/* ***********************************************************************
 *
 * Name       : recoverVault
 *
 * Description: Handles LUKS vault open failure. The vault is never
 *              destroyed — recreating it causes loss of critical data
 *              (encryption-provider.yaml, IPsec keys/certs, keyring)
 *              which prevents K8s and IPsec services from starting,
 *              making recovery via peer rsync impossible.
 *
 *              Instead, retry luksOpen up to 3 times (to handle
 *              transient I/O errors) and if all retries fail, log a
 *              critical alarm and return false to fail the service.
 *              Administrative manual intervention is required.
 *
 * ************************************************************************/
bool recoverVault(const char* vaultFile,
                  const char* volName, const char* mountPath,
                  const char* passphrase) {

    const int maxRetries = 3;
    const int retryDelaySec = 10;
    const int CRYPTSETUP_BAD_PASSPHRASE = 2;
    int lastExitCode = 0;

    log("LUKS vault open failed. Retrying luksOpen (max " +
        to_string(maxRetries) + " attempts) before failing.",
        LOG_WARNING);

    for (int attempt = 1; attempt <= maxRetries; ++attempt) {
        log("luksOpen retry attempt " + to_string(attempt) + "/" +
            to_string(maxRetries), LOG_INFO);

        sleep(retryDelaySec);

        lastExitCode = openLUKSVolumeWithStatus(string(vaultFile),
                                                volName,
                                                string(passphrase));
        if (lastExitCode == 0) {
            log("luksOpen succeeded on retry attempt " +
                to_string(attempt), LOG_INFO);
            if (!mountFilesystem(volName, mountPath,
                                 defaultDirectoryPath)) {
                log("Mount failed after successful luksOpen on retry.",
                    LOG_ERR);
                return false;
            }
            return true;
        }

        // Passphrase mismatch will never succeed on retry.
        if (lastExitCode == CRYPTSETUP_BAD_PASSPHRASE) {
            log("luksOpen failed with exit code 2 (bad passphrase). "
                "The vault passphrase does not match the current key. "
                "Administrative manual intervention is required. "
                "Possible actions: (1) Lock/unlock the host to "
                "re-provision the vault, (2) Reinstall the host. "
                "luks-fs-mgr service will now exit with failure.",
                LOG_CRIT);
            return false;
        }
    }

    // All retries exhausted — vault cannot be opened.
    // Do NOT destroy the vault. Critical data (encryption-provider.yaml,
    // IPsec keys/certs, keyring credentials) resides on the LUKS
    // filesystem. Destroying the vault would prevent K8s cluster startup
    // and IPsec SA establishment, making peer-based recovery impossible.
    log("LUKS vault open failed after " + to_string(maxRetries) +
        " retries (last exit code: " + to_string(lastExitCode) +
        "). Vault file: " + string(vaultFile) +
        ". The vault image may have a corrupted LUKS header or "
        "experienced a disk I/O error. "
        "Administrative manual intervention is required. "
        "Possible actions: (1) Lock/unlock the host to "
        "re-trigger provisioning, (2) Reinstall the host. "
        "luks-fs-mgr service will now exit with failure.", LOG_CRIT);

    return false;
}
/* ***********************************************************************
 *
 * Name       : handleResize
 *
 * Description: This function resizes the existing LUKS volume if there is
 *              change in volume size in the default configuration file.
 *
 * ************************************************************************/
int handleResize(string &passphrase, string &volName) {
    int rc = 0;
    int defaultsize = 0;
    int createdsize = 0;
    int status;
    string statusCommand, log_message, sizeStr;
    // create a JSON object to store the used attributes.
    json_object *jsonConfig;
    CreatedLuksConfig createdLuksConfig;
    LuksConfig luksConfig;
    json_object *usedAttributes = json_object_new_object();
    json_object *luksvolumesArray = json_object_new_array();
    json_object *attributesObj = json_object_new_object();
    // Parse default configuration and extract volume attributes
    if (!parseJSONConfig(configFile, luksConfig, &jsonConfig)) {
        rc = 1;
        goto cleanup;
    }
    // Parse the createdConfigfile and extract volume attributes
    if (!parseJSONConfig(createdConfigFile, createdLuksConfig,
                                              &jsonConfig)) {
        rc = 1;
        goto cleanup;
    } else {
        log("created_luks.json exists", LOG_INFO);
    }
    // Logging the successfully parsed attributes of created_luks.json
    log_message = "Vault File: " +
                                       string(createdLuksConfig.vaultFile) +
                         ", Vault Size: " +
                                       string(createdLuksConfig.vaultSize) +
                         ", Volume Name: " +
                                         string(createdLuksConfig.volName) +
                         ", Mount Path: " +
                                       string(createdLuksConfig.mountPath) +
                         ", Passphrase Type: " +
                                   string(createdLuksConfig.passphraseType);
    log(log_message, LOG_INFO);
    // Resizing logic begin here
    statusCommand = "cryptsetup status " +
                        string(createdLuksConfig.volName) + " 2>/dev/null";
    status = system(statusCommand.c_str());
    // Cryptsetup returns 0 on success and a non-zero value on error.
    // Return codes on failure:
    // 1 wrong parameters, 2 no permission (badpassphrase),
    // 3 out of memory, 4 wrong device specified,
    // 5 device already exists or device is busy.
    if (status == 0) {
        log("LUKS device is already open", LOG_INFO);
    } else {
        log("LUKS device is not open. Try opening", LOG_INFO);
        if (!openLUKSVolume(createdLuksConfig.vaultFile,
                            createdLuksConfig.volName,
                            passphrase.c_str())) {
            // Recovery: If luksOpen fails (e.g. corrupted header or
            // passphrase mismatch), retry and fail the service if
            // unsuccessful. The vault is never destroyed.
            if (!recoverVault(createdLuksConfig.vaultFile,
                              createdLuksConfig.volName,
                              createdLuksConfig.mountPath,
                              passphrase.c_str())) {
                rc = 1;
                goto cleanup;
            }
            volName = string(createdLuksConfig.volName);
            goto cleanup;
        }
        log("LUKS device is successfully opened", LOG_INFO);
    }
    defaultsize = checkVaultSize(luksConfig.vaultSize);
    createdsize = checkVaultSize(createdLuksConfig.vaultSize);
    volName = string(createdLuksConfig.volName);
    if (defaultsize > createdsize) {
        log("Resizing the vault file.", LOG_INFO);
        if (resizeVault(createdLuksConfig.vaultFile,
                        defaultsize,
                        createdLuksConfig.volName,
                        createdLuksConfig.mountPath,
                        passphrase.c_str())) {
            // Assigning values to attributes used to write
            // created_luks.json
            sizeStr = to_string(defaultsize) + "M";
            luksConfig.vaultSize = sizeStr.c_str();
            json_object_object_add(attributesObj, "PASSPHRASE_TYPE",
                json_object_new_string(createdLuksConfig.passphraseType));
            json_object_object_add(attributesObj, "VAULT_FILE",
                     json_object_new_string(createdLuksConfig.vaultFile));
            json_object_object_add(attributesObj, "VAULT_SIZE",
                     json_object_new_string(luksConfig.vaultSize));
            json_object_object_add(attributesObj, "VOL_NAME",
                        json_object_new_string(createdLuksConfig.volName));
            json_object_object_add(attributesObj, "MOUNT_PATH",
                      json_object_new_string(createdLuksConfig.mountPath));
            json_object_array_add(luksvolumesArray, attributesObj);
            json_object_object_add(usedAttributes, "luksvolumes",
                                                         luksvolumesArray);
            if (!writeJSONToFile(createdConfigFile, usedAttributes)) {
                log("Error writing JSON file.", LOG_ERR);
                rc = 1;
                goto cleanup;
            }
        } else {
            rc = 1;
            goto cleanup;
          }
    } else {
        log("No resizing required", LOG_INFO);
        // No Reszing to handle, start the service normally
        // Check if the mount path exists
        if (access(luksConfig.mountPath, F_OK) == 0) {
            string mount_command = "/usr/bin/mountpoint -q " +
                                 string(luksConfig.mountPath);
            int mountpoint_status = system(mount_command.c_str());
            // mountpoint has the following exit status values:
            // 0: success; the directory is a mountpoint,
            // or device is block device
            // 1: failure; incorrect invocation, permissions or system error
            // 32: failure; the directory is not a mountpoint,
            // or device is not a block device
            if (mountpoint_status != 0) {
                // Mount path directory is not mount point,
                // proceed to mount it
                if (!mountFilesystem(luksConfig.volName,
                                     luksConfig.mountPath,
                                     defaultDirectoryPath)) {
                    rc = 1;
                    goto cleanup;
                }
                log("Encrypted vault is mounted.", LOG_INFO);
            } else {
                log("Encrypted vault is already mounted.", LOG_INFO);
            }
        } else {
            statusCommand = "cryptsetup status " +
                 string(createdLuksConfig.volName) + " 2>/dev/null";
            status = system(statusCommand.c_str());
            if (status == 0) {
                log("LUKS device is already open and in use", LOG_INFO);
                if (!mountFilesystem(luksConfig.volName, luksConfig.mountPath,
                                 defaultDirectoryPath)) {
                    rc = 1;
                    goto cleanup;
                }
            } else {
                log("LUKS device is not open. Try opening", LOG_INFO);
                if (openLUKSVolume(createdLuksConfig.vaultFile,
                             createdLuksConfig.volName,
                             passphrase.c_str())) {
                    if (!mountFilesystem(luksConfig.volName,
                                 luksConfig.mountPath,
                                 defaultDirectoryPath)) {
                        rc = 1;
                        goto cleanup;
                     }
                 } else {
                     log("Unable to open LUKS device.", LOG_ERR);
                     rc = 1;
                     goto cleanup;
                 }
            }
            log("Encrypted vault is mounted.", LOG_INFO);
        }
    }
    cleanup:
        json_object_put(jsonConfig);
        json_object_put(usedAttributes);
        return (rc);
}
/* ***********************************************************************
 *
 * Name       : readRecordedVaultSizeMB
 *
 * Description: Returns the VAULT_SIZE recorded in created_luks.json, in MB,
 *              or 0 if the file is absent or cannot be read. It writes no
 *              log lines and runs no commands, so it is safe to use where
 *              the file may legitimately be missing or damaged.
 *
 * ************************************************************************/
int readRecordedVaultSizeMB() {
    int sizeMB = 0;
    json_object *root = json_object_from_file(createdConfigFile);
    if (!root)
        return 0;
    json_object *volumes = NULL;
    json_object *sizeObj = NULL;
    if (json_object_object_get_ex(root, "luksvolumes", &volumes) &&
        json_object_is_type(volumes, json_type_array) &&
        json_object_array_length(volumes) > 0) {
        json_object *volumeObj = json_object_array_get_idx(volumes, 0);
        if (json_object_object_get_ex(volumeObj, "VAULT_SIZE", &sizeObj) &&
            json_object_is_type(sizeObj, json_type_string)) {
            bool valid = true;
            sizeMB = checkVaultSize(json_object_get_string(sizeObj), &valid);
            if (!valid)
                sizeMB = 0;
        }
    }
    json_object_put(root);
    return sizeMB;
}
/* ***********************************************************************
 *
 * Name       : getVaultImageSizeMB
 *
 * Description: Returns the size of the vault image file in whole MB, or 0
 *              if it cannot be read.
 *
 * ************************************************************************/
int getVaultImageSizeMB(const string &vaultFile) {
    struct stat st;
    if (stat(vaultFile.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
        return 0;
    return static_cast<int>(st.st_size / (1024 * 1024));
}
enum VaultResizeResult {
    VAULT_RESIZE_OK,
    VAULT_RESIZE_FAILED,
    VAULT_RESIZE_UNMOUNTED
};
/* ***********************************************************************
 *
 * Name       : resizeVaultIfNeeded
 *
 * Description: Grows an open and mounted vault when luks_config.json asks
 *              for a larger VAULT_SIZE than created_luks.json records.
 *
 *              main() calls this after handleLegacyPassphraseMigration()
 *              has opened and mounted the vault. That handler returns
 *              true on success, so on that path handleResize(), the only
 *              other code that grows the vault, is not reached.
 *
 *              A failed resize with the vault still mounted is not fatal.
 *              The vault keeps its current size and created_luks.json is
 *              left unchanged, so the resize is tried again at the next
 *              start. There is deliberately no fall back to
 *              initialVolCreate(). If the vault cannot be mounted again
 *              after a failed resize, the caller must stop: the mount path
 *              is then a plain directory on the root filesystem.
 *
 * Returns    : VAULT_RESIZE_OK if no resize was needed or it succeeded,
 *              VAULT_RESIZE_FAILED if it failed and the vault is mounted,
 *              VAULT_RESIZE_UNMOUNTED if it failed and the vault could not
 *              be mounted again.
 *
 * ************************************************************************/
VaultResizeResult resizeVaultIfNeeded(const string &passphrase) {
    json_object *jsonConfig = NULL;
    json_object *jsonCreated = NULL;
    LuksConfig luksConfig;
    CreatedLuksConfig createdLuksConfig;
    VaultResizeResult result = VAULT_RESIZE_OK;

    if (parseJSONConfig(configFile, luksConfig, &jsonConfig) &&
        parseJSONConfig(createdConfigFile, createdLuksConfig,
                        &jsonCreated)) {
        int wanted = checkVaultSize(luksConfig.vaultSize);
        int current = checkVaultSize(createdLuksConfig.vaultSize);
        if (wanted > current) {
            log("Resizing the vault file from " + to_string(current) +
                "M to " + to_string(wanted) + "M.", LOG_INFO);
            if (resizeVault(createdLuksConfig.vaultFile, wanted,
                            createdLuksConfig.volName,
                            createdLuksConfig.mountPath,
                            passphrase.c_str())) {
                // Record the new size and keep every other field, such as
                // PASSPHRASE_TYPE and LEGACY_KEYSLOT_REMOVED, as they are.
                json_object *volumes = NULL;
                if (json_object_object_get_ex(jsonCreated, "luksvolumes",
                                              &volumes)) {
                    json_object *volumeObj =
                        json_object_array_get_idx(volumes, 0);
                    string newSize = to_string(wanted) + "M";
                    json_object_object_add(volumeObj, "VAULT_SIZE",
                        json_object_new_string(newSize.c_str()));
                    if (!writeJSONToFile(createdConfigFile, jsonCreated)) {
                        log("Error writing JSON file.", LOG_ERR);
                        result = VAULT_RESIZE_FAILED;
                    }
                }
            } else {
                result = VAULT_RESIZE_FAILED;
                log("Resize failed. The vault keeps its current size and "
                    "the resize is retried at the next start.", LOG_ERR);
                // resizeVault() unmounts the vault first. If a later step
                // failed, mount it again so the platform keeps working.
                string mountpointCmd = "/usr/bin/mountpoint -q " +
                                       string(createdLuksConfig.mountPath);
                if (system(mountpointCmd.c_str()) != 0) {
                    if (!remountFilesystem(createdLuksConfig.volName,
                                           createdLuksConfig.mountPath)) {
                        log("Could not mount the vault again after the "
                            "failed resize.", LOG_ERR);
                        result = VAULT_RESIZE_UNMOUNTED;
                    }
                }
            }
        }
    } else {
        log("Cannot read the vault configuration; skipping the vault size "
            "check.", LOG_WARNING);
    }
    if (jsonConfig)
        json_object_put(jsonConfig);
    if (jsonCreated)
        json_object_put(jsonCreated);
    return result;
}
/* ***********************************************************************
 *
 * Name       : initialVolCreate
 *
 * Description: This function reads the default configuration file and
 *              creates the vault file, setups the LUKS encryption,
 *              unseals the LUKS volume, create file system and mount
 *              the file system.
 *              Once the LUKS voume is created, it writes the configuration
 *              in new file.
 *
 * ************************************************************************/
int initialVolCreate(string &passphrase, string &volName) {
    int rc = 0;
    int size, status;
    bool vaultExisted = false;
    size_t lastSlashPos;
    string log_message, sizeStr, ppType;
    string modifiedVaultFile, mountPath, statusCommand;
    // create a JSON object to store the used attributes.
    json_object *jsonConfig;
    LuksConfig luksConfig;
    CreatedLuksConfig createdLuksConfig;
    json_object *usedAttributes = json_object_new_object();
    json_object *luksvolumesArray = json_object_new_array();
    json_object *attributesObj = json_object_new_object();
    // Parse default configuration and extract volume attributes
    if (!parseJSONConfig(configFile, luksConfig, &jsonConfig)) {
        rc = 1;
        goto cleanup;
    }
    // Execute the below code when service start during first boot
    // Create default directory for the service to create FS and mount
    if (!createDefaultDirectory(defaultDirectoryPath)) {
        rc = 1;
        goto cleanup;
    }
    log_message = "Vault File: " + string(luksConfig.vaultFile) +
                     ", Vault Size: " + string(luksConfig.vaultSize) +
                     ", Volume Name: " + string(luksConfig.volName) +
                     ", Mount Path: " + string(luksConfig.mountPath);
    log(log_message, LOG_INFO);
    // Create a new string to hold the created values
    modifiedVaultFile = luksConfig.vaultFile;
    mountPath = luksConfig.mountPath;
    volName = luksConfig.volName;
    // Check if directory path is provided in vaultFile
    lastSlashPos = modifiedVaultFile.rfind('/');
    if (lastSlashPos == string::npos) {
        // No directory path provided, use default directory
        modifiedVaultFile = "/var/luks/stx/" + modifiedVaultFile;
    }
    // Check if the vault file exists
    if ((access(luksConfig.vaultFile, F_OK) == 0) ||
           (access(modifiedVaultFile.c_str(), F_OK) == 0)) {
        // The vault file exists, proceed to unseal
        vaultExisted = true;
        statusCommand = "cryptsetup status " +
            string(luksConfig.volName) + " 2>/dev/null";
        status = system(statusCommand.c_str());
        // Cryptsetup returns 0 on success and a non-zero value on error.
        // Return codes on failure:
        // 1 wrong parameters, 2 no permission (badpassphrase),
        // 3 out of memory, 4 wrong device specified,
        // 5 device already exists or device is busy.
        if (status == 0) {
            log("LUKS device is already open", LOG_INFO);
        } else {
            log("LUKS device is not open. Try opening", LOG_INFO);
            if (!openLUKSVolume(modifiedVaultFile.c_str(),
                                luksConfig.volName, passphrase.c_str())) {
                // Recovery: If luksOpen fails (e.g. passphrase mismatch
                // after upgrade where created_luks.json was lost), retry
                // and fail the service if unsuccessful.
                if (!recoverVault(modifiedVaultFile.c_str(),
                                  luksConfig.volName,
                                  luksConfig.mountPath,
                                  passphrase.c_str())) {
                    rc = 1;
                    goto cleanup;
                }
                goto write_config;
            }
            log("LUKS device is successfully opened", LOG_INFO);
         }
        // Check if the mount path exists
        if (access(luksConfig.mountPath, F_OK) == 0) {
            string mount_command = "/usr/bin/mountpoint -q " +
                                 string(luksConfig.mountPath);
            int mountpoint_status = system(mount_command.c_str());
            // mountpoint has the following exit status values:
            // 0: success; the directory is a mountpoint,
            // or device is block device
            // 1: failure; incorrect invocation, permissions or system error
            // 32: failure; the directory is not a mountpoint,
            // or device is not a block device on
            if (mountpoint_status != 0) {
                // Mount path directory is not mount point,
                // proceed to mount it
                if (!mountFilesystem(luksConfig.volName,
                              luksConfig.mountPath, defaultDirectoryPath)) {
                    rc = 1;
                    goto cleanup;
                }
                log("Encrypted vault is mounted.", LOG_INFO);
            } else {
                log("Encrypted vault is already mounted.", LOG_INFO);
              }
        } else {
            // Mount path does not exist, create filesystem and then mount
            if (!createFilesystem(luksConfig.volName)) {
                log("Error creating filesystem", LOG_ERR);
                rc = 1;
                goto cleanup;
            }
            if (!mountFilesystem(luksConfig.volName, luksConfig.mountPath,
                                defaultDirectoryPath)) {
                rc = 1;
                goto cleanup;
            }
            log("Encrypted vault is mounted.", LOG_INFO);
        }
    } else {
        // The vault file does not exist, create it
        // Create the necessary directories if they don't exist
        log("The vault image file does not exist, creating one", LOG_INFO);
        size = checkVaultSize(luksConfig.vaultSize);
        if (!createVaultFile(modifiedVaultFile.c_str(), size)) {
            log("Error creating LUKS vault image file", LOG_ERR);
            rc = 1;
            goto cleanup;
        }
        // Set up LUKS encryption
        if (!setupLUKSEncryption(modifiedVaultFile.c_str(),
                             passphrase.c_str())) {
            log("Error setting up LUKS encryption", LOG_ERR);
            rc = 1;
            goto cleanup;
        }
        // Open LUKS Volume
        if (!openLUKSVolume(modifiedVaultFile.c_str(), luksConfig.volName,
                        passphrase.c_str())) {
            log("Error opening LUKS volume", LOG_ERR);
            rc = 1;
            goto cleanup;
        }
        // Create filesystem
        if (!createFilesystem(luksConfig.volName)) {
            log("Error creating filesystem", LOG_ERR);
            rc = 1;
            goto cleanup;
        }
        // Mount filesystem
        if (!mountFilesystem(luksConfig.volName, luksConfig.mountPath,
                         defaultDirectoryPath)) {
            rc = 1;
            goto cleanup;
        }
        log("Encrypted vault is set up and mounted.", LOG_INFO);
    }
    write_config:
    if (!isMountPathValid(luksConfig.mountPath, defaultDirectoryPath)) {
        log("Mount path is not valid, using default mount path.", LOG_INFO);
        mountPath = defaultMountPath;  // Use default mount path
    }
    // Assigning values to attributes used to write created_luks.json
    size = checkVaultSize(luksConfig.vaultSize);
    if (vaultExisted) {
        // An existing vault keeps the size it has. luks_config.json only
        // says what size is wanted, and a resize may have failed or not
        // run yet, so recording the wanted size would hide the difference
        // and the resize would never be tried again. Keep the size that
        // was recorded; if that is unknown, use the size of the image.
        int knownSize = readRecordedVaultSizeMB();
        if (knownSize <= 0)
            knownSize = getVaultImageSizeMB(modifiedVaultFile);
        if (knownSize > 0)
            size = knownSize;
    }
    sizeStr = to_string(size) + "M";
    ppType = getPassPhraseType();
    createdLuksConfig.vaultSize = sizeStr.c_str();
    createdLuksConfig.vaultFile = modifiedVaultFile.c_str();
    createdLuksConfig.volName = luksConfig.volName;
    createdLuksConfig.mountPath = mountPath.c_str();
    createdLuksConfig.passphraseType = ppType.c_str();
    json_object_object_add(attributesObj, "PASSPHRASE_TYPE",
                json_object_new_string(createdLuksConfig.passphraseType));
    json_object_object_add(attributesObj, "VAULT_FILE",
                     json_object_new_string(createdLuksConfig.vaultFile));
    json_object_object_add(attributesObj, "VAULT_SIZE",
                     json_object_new_string(createdLuksConfig.vaultSize));
    json_object_object_add(attributesObj, "VOL_NAME",
                        json_object_new_string(createdLuksConfig.volName));
    json_object_object_add(attributesObj, "MOUNT_PATH",
                      json_object_new_string(createdLuksConfig.mountPath));
    json_object_array_add(luksvolumesArray, attributesObj);
    json_object_object_add(usedAttributes, "luksvolumes", luksvolumesArray);
    if (!writeJSONToFile(createdConfigFile, usedAttributes)) {
        log("Error writing JSON file.", LOG_ERR);
        rc = 1;
        goto cleanup;
    }
    cleanup:
        json_object_put(jsonConfig);
        json_object_put(usedAttributes);
        return (rc);
}
/* ***********************************************************************
 *
 * Name       : monitorLUKSVolume
 *
 * Description: This function monitors the LUKS volume status and runs
 *              in loop until there's any issue with the LUKS volume.
 *              It uses inotifywait for reactive sync on filesystem changes
 *              and a periodic full sync as a safety net against lost
 *              inotify events.
 *
 * ************************************************************************/
void monitorLUKSVolume(bool isController, const string& volumeName,
                      PassphraseGenerator *generator) {
    log("Monitoring LUKS volume: " + volumeName, LOG_INFO);
    // An empty volume name is a programming error: the "cryptsetup status"
    // check below would fail immediately, break the loop, and let the
    // daemon exit cleanly, which pmon (passive, critical) counts as a
    // process failure and escalates to a host reboot loop. Fail loudly
    // instead of exiting quietly so the real fault is visible.
    if (volumeName.empty()) {
        log("monitorLUKSVolume called with an empty volume name; refusing "
            "to monitor. This indicates the volume name was not resolved "
            "upstream.", LOG_ERR);
        return;
    }
    string softwareVersion = getSoftwareVersion();
    if (softwareVersion.empty()) {
        log("Could not get software version from /etc/build.info", LOG_ERR);
        return;
    }
    string platformConfigPath = "/opt/platform/config/"
                 +softwareVersion+"/kubernetes/encryption-provider.yaml";
    time_t lastFullSync = 0;
    bool wasSimplex = false;

    while (!exitFlag.load()) {
        // Handle SIGUSR1: remove legacy keyslot when signaled
        if (removeLegacyKeyslotFlag.exchange(false)) {
            tryRemoveLegacyKeyslot(generator);
        }

        string statusCommand = "cryptsetup status " + volumeName +
                                                           " 2>/dev/null";
        int status = system(statusCommand.c_str());
        if (status != 0) {
            string errorMessage = "LUKS volume is not in use. "
                                  "Error code: " + to_string(status);
            log(errorMessage, LOG_ERR);
            break;
        }
        if (isController == true) {
            // Check on every pass whether this is a simplex/standalone
            // system, using the platform flag file. The flag exists while
            // a controller is installed alone and is removed when the
            // second controller joins, which happens after this daemon
            // has started. Reading it only once at start would leave the
            // daemon skipping sync for the rest of its life.
            bool isSimplex = (access(PLATFORM_SIMPLEX_MODE, F_OK) == 0);
            if (isSimplex && !wasSimplex) {
                log("Simplex system detected, skipping sync", LOG_INFO);
                wasSimplex = true;
            } else if (!isSimplex && wasSimplex) {
                log("System no longer in simplex mode, resuming sync",
                    LOG_INFO);
                wasSimplex = false;
                // Changes made while skipping were never replicated.
                // Force the full sync below to run on this pass.
                lastFullSync = 0;
            }
            // encyption-provider.yaml should only be present in luks volume,
            // incase if it is present in
            // /opt/platform/config/${sftw_ver}/kubernetes, then delete it
            if (access(platformConfigPath.c_str(), F_OK) == 0) {
                string outResult;
                string delEncryptionFileCmd = "/usr/bin/rm -f " +
                                      platformConfigPath;
                log("Delete File:  "+delEncryptionFileCmd, LOG_INFO);
                int rc = execCmd(delEncryptionFileCmd, outResult);
                if (rc != 0) {
                    // Continue in the error case, so that it can
                    // be tried to delete the file again.
                    log("Command failed:  " + delEncryptionFileCmd +
                        " Error code: " + to_string(rc), LOG_ERR);
                }
            }
            if (!isSimplex) {
                int rc = syncLuksVolumeChange(luksControllerDataPath);
                if (rc != 0) {
                    log("Sync failed. Error code: " + to_string(rc),
                        LOG_ERR);
                    break;
                }
                // Periodic full sync to guard against lost inotify events
                time_t now = time(NULL);
                if ((now - lastFullSync) >= PERIODIC_SYNC_INTERVAL_SECS) {
                    log("Periodic full sync of LUKS controller data",
                        LOG_INFO);
                    syncLuksVolume();
                    lastFullSync = now;
                }
            } else {
                // Simplex: no sync needed, just sleep to avoid busy loop
                sleep(60);
            }
        } else {
            log("Not a controller node. Exiting the service", LOG_INFO);
            break;
        }
    }
}
/* ***********************************************************************
 *
 * Name       : checkPersonality
 *
 * Description: This function checks the personality of the host
 *              where service is running and sets the output controller
 *              flag accordingly.
 *
 * ************************************************************************/
int checkPersonality(bool &isController) {
    string output = "";
    string logMsg = "";
    isController = false;
    log("Checking host personality", LOG_INFO);
    string facterPersonalityCmd = "FACTERLIB=/usr/share/puppet/modules/"
                       "platform/lib/facter/ facter | egrep \"personality\"";
    // Check if host is a controller
    int rc = execCmd(facterPersonalityCmd, output);
    if (rc != 0) {
        logMsg = "Command " + facterPersonalityCmd +
                 " failed: Unable to fetch FACTER personality. "
                 " Error code: "+to_string(rc);
        log(logMsg, LOG_ERR);
    } else {
        // Process the output
        size_t pos = output.find("controller");
        if (pos != string::npos) {
            log("Host personality is controller.", LOG_INFO);
            isController = true;
        } else {
            log("Host personality is not controller.", LOG_INFO);
        }
    }
    return rc;
}
/* ***********************************************************************
 *
 * Name       : restoreStagingData
 *
 * Description: On a cloned system, if a staging directory exists, this
 *              function copies the staged files into the freshly created
 *              LUKS mount point and removes the staging directory.
 *              This allows clone operations to preserve LUKS-protected
 *              data across hardware ID changes.
 *
 * ************************************************************************/
bool restoreStagingData(const char *mountPath) {
    if (access(stagingDirectoryPath, F_OK) != 0) {
        return true;
    }
    log("Clone staging directory detected, restoring data to LUKS volume",
        LOG_INFO);
    string cpCmd = "/usr/bin/cp -a " + string(stagingDirectoryPath) +
                   "/. " + string(mountPath) + "/";
    string outResult;
    int rc = execCmd(cpCmd, outResult);
    if (rc != 0) {
        log("Failed to restore staging data. Error code: " +
            to_string(rc), LOG_ERR);
        return false;
    }
    // Sanity check: prevent rm -rf on unexpected paths
    string stagingPath(stagingDirectoryPath);
    if (stagingPath.empty() || stagingPath == "/") {
        log("Refusing to remove invalid staging path: " + stagingPath, LOG_ERR);
        return false;
    }
    string rmCmd = "/usr/bin/rm -rf " + stagingPath;
    rc = execCmd(rmCmd, outResult);
    if (rc != 0) {
        log("Failed to remove staging directory. Error code: " +
            to_string(rc), LOG_ERR);
        return false;
    }
    log("Clone staging data restored successfully", LOG_INFO);
    return true;
}
/* ***********************************************************************
 *
 * Name       : holdBackTpmSelection
 *
 * Description: main() does not use the TPM passphrase yet: unsealing it
 *              for a vault on the TPM, and sealing one only for a new
 *              vault, come with a later change. Until then a TPM
 *              selection is not acted on:
 *              - a host not yet on TPM keeps the HWID_V2 passphrase, and
 *                the selection is reset so created_luks.json records
 *                HWID_V2;
 *              - a host recorded as TPM cannot be opened by this version;
 *                it exits with failure and the vault is left unchanged.
 *              No host is recorded as TPM before the owner-auth file
 *              exists, and nothing creates that file yet.
 *
 * Returns    : true to continue with mechanism (HWID_V2), false if the
 *              daemon must exit (logged at LOG_CRIT).
 *
 * ************************************************************************/
bool holdBackTpmSelection(PassphraseMechanism &mechanism) {
    if (mechanism != TPM_EncryptedFile)
        return true;
    if (readRecordedPassphraseType() == "TPM") {
        log("This LUKS-FS is recorded as protected by the TPM, but this"
            " version of luks-fs-mgr cannot open a TPM vault. The LUKS-FS is"
            " intact and has not been changed.", LOG_CRIT);
        return false;
    }
    log("The TPM is available, but the TPM passphrase is not used by this"
        " version; using the HWID_V2 passphrase", LOG_INFO);
    mechanism = HWID_SystemUUID;
    lastSelectedMechanism = mechanism;
    return true;
}

int main() {
    int rc = 0;
    bool isController = false;
    int ret = daemon(0, 0);
    if (ret != 0) {
        string errorMessage = "Failed to run luks-fs-mgr as daemon service. "
                              "Error code: " + to_string(ret);
        log(errorMessage, LOG_ERR);
        return ret;
    }
    // Create PID file
    ret = daemonCreatePidfile();
    if (ret != 0) {
        string errorMessage = "Failed to create pid file for luks-fs-mgr. "
                              "Error code: " + to_string(ret);
        log(errorMessage, LOG_ERR);
        return ret;
    }
    // Check personality of host
    ret = checkPersonality(isController);
    if (ret != 0) {
        string errorMessage = "Failed to get the personality. "
                              "Error code: " + to_string(ret);
        log(errorMessage, LOG_ERR);
        return ret;
    }
    // Install signal handler for termination signals
    signal(SIGTERM, luksMgrSignalHandler);
    signal(SIGUSR1, luksMgrSignalHandler);

    string passphrase;
    string volName;
    // Getting Passphrase from passphraseGenerator
    PassphraseMechanism selectedMechanism;
    if (!passPhraseType(selectedMechanism)) {
        // The reason, with what to check, has been logged at LOG_CRIT.
        // No passphrase exists without the TPM, so recoverVault() is not
        // called and the vault stays unopened and unchanged. A stop
        // request during the device wait is a normal exit.
        return exitFlag.load() ? 0 : 1;
    }
    if (!holdBackTpmSelection(selectedMechanism))
        return 1;
    auto passphraseGenerator =
      PassphraseGeneratorFactory::createPassphraseGenerator(selectedMechanism);
    bool passStatus = passphraseGenerator->generatePassphrase(passphrase);
    // Validating if passphrase is empty
    if (passphrase.empty() || passStatus == false) {
        log("Passphrase generation failed or"
                            " returned an empty passphrase.", LOG_ERR);
        return 1;
    }
    if (access(createdConfigFile, F_OK) == 0) {
        if (!handleLegacyPassphraseMigration(passphrase,
                                             passphraseGenerator.get(),
                                             volName)) {
            // Migration not needed or failed — normal flow
            rc = handleResize(passphrase, volName);
            if (rc != 0) {
                log("handleResize failed (rc=" + to_string(rc) +
                    "), falling back to initialVolCreate", LOG_WARNING);
                rc = initialVolCreate(passphrase, volName);
                if (rc != 0) {
                    log("Initial volume creation also failed. "
                        "Error code: " + to_string(rc), LOG_ERR);
                    return rc;
                }
            }
        } else {
            // The handler opened and mounted the vault, so handleResize()
            // is not reached. Still grow the vault if a larger size is
            // configured. A failure with the vault still mounted is logged
            // and the vault stays usable. If the vault is left unmounted,
            // stop here: the later steps would write to the root
            // filesystem, and the sync would push an empty directory to
            // the peer controller.
            VaultResizeResult resizeResult = resizeVaultIfNeeded(passphrase);
            if (resizeResult == VAULT_RESIZE_UNMOUNTED) {
                log("Vault resize failed and the vault is not mounted. "
                    "Exiting.", LOG_ERR);
                return 1;
            } else if (resizeResult == VAULT_RESIZE_FAILED) {
                log("Vault resize did not complete; continuing with the "
                    "current vault size.", LOG_WARNING);
            }
        }
    } else {
        rc = initialVolCreate(passphrase, volName);
        if (rc != 0) {
            log("Initial volume creation failed. Error code: " +
                 to_string(rc), LOG_ERR);
            return rc;
        }
    }

    // Remove legacy keyslot if upgrade is complete (no rollback possible).
    // tryRemoveLegacyKeyslot checks .usm_upgrade_in_progress internally.
    tryRemoveLegacyKeyslot(passphraseGenerator.get());

    // Restore staged clone data if present
    if (!restoreStagingData(defaultMountPath)) {
        log("Staging data restore failed.", LOG_ERR);
        return 1;
    }
    rc = copyKubeProviderFile(isController);
    if (rc != 0) {
        log("copyKubeProviderFile() failed. Error code: "
            +to_string(rc), LOG_ERR);
        return rc;
    }
    monitorLUKSVolume(isController, volName, passphraseGenerator.get());
    return rc;
}
