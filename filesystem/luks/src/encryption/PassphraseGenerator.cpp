/*
 * Copyright (c) 2023,2026 Wind River Systems, Inc.
*
* SPDX-License-Identifier: Apache-2.0
*
 */

/**
  * @SourceFile
  * Passphrase Generator.
  *
  */

#include <string>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <iostream>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <syslog.h>
#include <unistd.h>
#include "PassphraseGenerator.h"
#include "TpmConstants.h"
using namespace std;

// An owner auth is at most one hash digest (64 bytes); anything much larger
// is not a valid owner-auth file.
static const off_t MAX_OWNER_AUTH_FILE_BYTES = 1024;

// Upper bound for readRandomBytes(); the passphrase is TPM_PASSPHRASE_SIZE.
static const int MAX_RANDOM_BYTES = 4096;

/* ***********************************************************************
 *
 * Name       : logMsg
 *
 * Description: Writes one message to syslog the same way luks-fs-mgr.cpp
 *              does (ident luks-fs-mgr, facility LOG_DAEMON), so these
 *              messages land in daemon.log. Never pass a secret.
 *
 * ************************************************************************/
static void logMsg(int priority, const string &message) {
    openlog("luks-fs-mgr", LOG_PID | LOG_NDELAY, LOG_DAEMON);
    syslog(priority, "%s", message.c_str());
}

/* ***********************************************************************
 *
 * Name       : runCmd
 *
 * Description: Helper function to execute a shell command and capture
 *              its stdout output. Strips the trailing newline.
 *
 * ************************************************************************/
static bool runCmd(const string &cmd, string &result) {
    const int MAX_BUF = 256;
    char buf[MAX_BUF];
    result = "";

    FILE *fstream = popen(cmd.c_str(), "r");
    if (!fstream)
        return false;

    while (!feof(fstream)) {
        if (fgets(buf, MAX_BUF, fstream) != NULL)
            result.append(buf);
    }
    pclose(fstream);

    if (!result.empty())
        result = result.substr(0, result.size() - 1);
    return true;
}

/* ***********************************************************************
 *
 * Name       : sha256sumOfInput
 *
 * Description: Runs sha256sum directly (no shell), writes input to its
 *              stdin and returns its output with the trailing newline
 *              removed, for example "<64 hex digits>  -".
 *
 *              The HWID passphrase is SHA256 of hardware identifiers that
 *              only root can read. They were passed as
 *                  echo -n "<identifiers>" | sha256sum
 *              which put them on the "sh -c" command line, where any user
 *              could read them from the process list and compute the
 *              passphrase. Here they never appear on any command line.
 *
 *              The output is byte for byte what the old command gave, so
 *              existing vaults still open. The command is fixed, so no
 *              input reaches a shell.
 *
 * Returns    : true if sha256sum ran and exited 0.
 *
 * ************************************************************************/
static bool sha256sumOfInput(const string &input, string &result) {
    result.clear();
    int toChild[2];
    int fromChild[2];
    if (pipe(toChild) != 0)
        return false;
    if (pipe(fromChild) != 0) {
        close(toChild[0]);
        close(toChild[1]);
        return false;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(toChild[0]);
        close(toChild[1]);
        close(fromChild[0]);
        close(fromChild[1]);
        return false;
    }
    if (pid == 0) {
        // child: stdin from toChild, stdout to fromChild
        dup2(toChild[0], STDIN_FILENO);
        dup2(fromChild[1], STDOUT_FILENO);
        close(toChild[0]);
        close(toChild[1]);
        close(fromChild[0]);
        close(fromChild[1]);
        execlp("sha256sum", "sha256sum", static_cast<char *>(NULL));
        _exit(127);
    }

    close(toChild[0]);
    close(fromChild[1]);

    // Do not die if sha256sum exits before reading all of its input.
    struct sigaction ignore;
    struct sigaction previous;
    memset(&ignore, 0, sizeof(ignore));
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    sigaction(SIGPIPE, &ignore, &previous);

    bool wroteAll = true;
    size_t done = 0;
    while (done < input.size()) {
        ssize_t n = write(toChild[1], input.data() + done,
                          input.size() - done);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            wroteAll = false;
            break;
        }
        done += static_cast<size_t>(n);
    }
    close(toChild[1]);
    sigaction(SIGPIPE, &previous, NULL);

    char buf[256];
    for (;;) {
        ssize_t n = read(fromChild[0], buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        result.append(buf, static_cast<size_t>(n));
    }
    close(fromChild[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            result.clear();
            return false;
        }
    }
    if (!wroteAll || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        result.clear();
        return false;
    }
    // Same trimming as runCmd(): drop the final character (the newline).
    if (!result.empty())
        result = result.substr(0, result.size() - 1);
    return true;
}

/* ***********************************************************************
 *
 * Name       : LegacyHWIDPassphraseGenerator
 *
 * Description: Legacy passphrase generator.
 *              Formula: SHA256(system-uuid + baseboard-serial + chassis-serial)
 *              Kept for backward compatibility during migration from stx 12
 *              and earlier.
 *
 * ************************************************************************/
class LegacyHWIDPassphraseGenerator : public PassphraseGenerator {
 public:
    bool generatePassphrase(string &shaPhrase) override {
        try {
            string system_uuid, baseboard_serial, chassis_serial;

            if (!runCmd("dmidecode -s system-uuid", system_uuid))
                throw runtime_error(
                    "system_uuid: Command execution failed.");
            if (!runCmd("dmidecode -s baseboard-serial-number",
                        baseboard_serial))
                throw runtime_error(
                    "baseboard-serial: Command execution failed.");
            if (!runCmd("dmidecode -s chassis-serial-number",
                        chassis_serial))
                throw runtime_error(
                    "chassis-serial: Command execution failed.");

            string concat_string = system_uuid + baseboard_serial +
                                   chassis_serial;

            bool hashed = sha256sumOfInput(concat_string, shaPhrase);
            clearSensitiveString(concat_string);
            clearSensitiveString(system_uuid);
            clearSensitiveString(baseboard_serial);
            clearSensitiveString(chassis_serial);
            if (!hashed)
                throw runtime_error("SHA256 execution failed.");

            return true;
        } catch (const exception &ex) {
            cerr << "Error: " << ex.what() << endl;
            return false;
        }
    }
};

/* ***********************************************************************
 *
 * Name       : HWIDSystemUUIDGenerator
 *
 * Description: New passphrase generator.
 *              Formula: SHA256(system-uuid)
 *              Only depends on the motherboard UUID, which is stable
 *              across chassis/baseboard swaps.
 *
 * ************************************************************************/
class HWIDSystemUUIDGenerator : public PassphraseGenerator {
 public:
    bool generatePassphrase(string &shaPhrase) override {
        try {
            string system_uuid;

            if (!runCmd("dmidecode -s system-uuid", system_uuid))
                throw runtime_error(
                    "system_uuid: Command execution failed.");

            bool hashed = sha256sumOfInput(system_uuid, shaPhrase);
            clearSensitiveString(system_uuid);
            if (!hashed)
                throw runtime_error("SHA256 execution failed.");

            return true;
        } catch (const exception &ex) {
            cerr << "Error: " << ex.what() << endl;
            return false;
        }
    }

    bool generateLegacyPassphrase(string &shaPhrase) override {
        LegacyHWIDPassphraseGenerator legacy;
        return legacy.generatePassphrase(shaPhrase);
    }
};


/* ***********************************************************************
 *
 * Name       : clearSensitiveString
 *
 * Description: Zero-fills the whole buffer of a string that held a secret
 *              through a volatile pointer, so the compiler cannot drop the
 *              stores as dead, then empties the string.
 *
 * ************************************************************************/
void clearSensitiveString(string &s) {
    size_t cap = s.capacity();
    if (cap > 0) {
        // Stays within the existing allocation, so no reallocation (and
        // no stray copy of the secret) happens here.
        s.resize(cap);
        volatile char *p = &s[0];
        for (size_t i = 0; i < cap; ++i)
            p[i] = 0;
    }
    s.clear();
}

/* ***********************************************************************
 *
 * Name       : cryptsetupWithPassphrase
 *
 * Description: Runs "cryptsetup <subcommand> <args> --key-file=-" and
 *              writes the passphrase to its stdin. Unlike the previous
 *              echo-into-a-shell pattern, the passphrase is never part of
 *              any command line, so it cannot be read from the process
 *              list. SIGPIPE is ignored while writing, because the daemon
 *              must not die if cryptsetup exits before reading its input.
 *
 * Returns    : cryptsetup exit code, or -1 if the command could not be
 *              started or ended abnormally.
 *
 * ************************************************************************/
int cryptsetupWithPassphrase(const string &subcommand, const string &args,
                             const string &passphrase) {
    string cmd = "cryptsetup " + subcommand;
    if (!args.empty())
        cmd += " " + args;
    cmd += " --key-file=-";

    struct sigaction ignore;
    struct sigaction previous;
    memset(&ignore, 0, sizeof(ignore));
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    sigaction(SIGPIPE, &ignore, &previous);

    int rc = -1;
    FILE *pipeToChild = popen(cmd.c_str(), "w");
    if (pipeToChild) {
        size_t written = fwrite(passphrase.data(), 1, passphrase.size(),
                                pipeToChild);
        if (written != passphrase.size())
            logMsg(LOG_WARNING, "cryptsetup " + subcommand +
                   ": could not write the full passphrase to cryptsetup");
        int status = pclose(pipeToChild);
        if (status != -1 && WIFEXITED(status))
            rc = WEXITSTATUS(status);
    } else {
        logMsg(LOG_ERR, "cryptsetup " + subcommand +
               ": could not start the command");
    }

    sigaction(SIGPIPE, &previous, NULL);
    return rc;
}

/* ***********************************************************************
 *
 * Name       : generateHwidPassphrase
 *
 * Description: Computes the HWID passphrase for the requested variant.
 *              HWID_SystemUUID = SHA256(system-uuid), the current scheme.
 *              HWID_Firmware = SHA256(system-uuid + baseboard-serial +
 *              chassis-serial), the legacy scheme, used only to open
 *              volumes created by older releases. The byte layout is the
 *              one the existing volumes were created with and must not
 *              change.
 *
 * ************************************************************************/
bool generateHwidPassphrase(PassphraseMechanism variant,
                            string &passphrase) {
    switch (variant) {
        case HWID_SystemUUID: {
            HWIDSystemUUIDGenerator generator;
            return generator.generatePassphrase(passphrase);
        }
        case HWID_Firmware: {
            LegacyHWIDPassphraseGenerator generator;
            return generator.generatePassphrase(passphrase);
        }
        default:
            logMsg(LOG_ERR, "generateHwidPassphrase: not an HWID variant");
            return false;
    }
}

/* ***********************************************************************
 *
 * Name       : readRandomBytes
 *
 * Description: Reads exactly count random bytes from /dev/urandom into
 *              bytes as raw binary. On any failure bytes is left empty.
 *
 * ************************************************************************/
bool readRandomBytes(string &bytes, int count) {
    bytes.clear();
    if (count <= 0 || count > MAX_RANDOM_BYTES)
        return false;

    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        logMsg(LOG_ERR, string("Could not open /dev/urandom: ") +
               strerror(errno));
        return false;
    }

    string buf(static_cast<size_t>(count), '\0');
    size_t total = static_cast<size_t>(count);
    size_t got = 0;
    while (got < total) {
        ssize_t n = read(fd, &buf[got], total - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        got += static_cast<size_t>(n);
    }
    close(fd);

    if (got != total) {
        logMsg(LOG_ERR, "Could not read enough random bytes");
        clearSensitiveString(buf);
        return false;
    }
    bytes.swap(buf);
    return true;
}

/* ***********************************************************************
 *
 * Name       : readOwnerAuthFromFile
 *
 * Description: Reads the shared platform TPM owner auth. Platform
 *              provisioning creates the file; this function only reads
 *              it and never creates, sets or changes it. The content is
 *              returned as raw bytes. The content is never logged.
 *
 *              Returns false when the file is absent, unreadable, empty,
 *              not a regular file or implausibly large. The caller decides
 *              what that means (HWID fallback on a host not yet on TPM,
 *              owner-auth fault on a host with PASSPHRASE_TYPE=TPM).
 *
 * ************************************************************************/
bool readOwnerAuthFromFile(const string &path, string &auth) {
    auth.clear();
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        logMsg(LOG_WARNING, "Owner auth file " + path + " not readable: " +
               strerror(errno));
        return false;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size > MAX_OWNER_AUTH_FILE_BYTES) {
        logMsg(LOG_WARNING, "Owner auth file " + path +
               " is not a regular file of plausible size");
        close(fd);
        return false;
    }

    string buf(static_cast<size_t>(st.st_size), '\0');
    size_t total = buf.size();
    size_t got = 0;
    while (got < total) {
        ssize_t n = read(fd, &buf[got], total - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        got += static_cast<size_t>(n);
    }
    close(fd);

    if (got != total) {
        logMsg(LOG_WARNING, "Owner auth file " + path +
               " could not be read completely");
        clearSensitiveString(buf);
        return false;
    }
    auth.swap(buf);
    return true;
}

bool readPlatformOwnerAuth(string &auth) {
    return readOwnerAuthFromFile(TPM_OWNER_AUTH_FILE, auth);
}

// SGX passphrase generator (stub)
class SGXPassphraseGenerator : public PassphraseGenerator {
 public:
    bool generatePassphrase(string &shaPhrase) override {
        // Pretend like shaPhrase is used, to avoid getting the
        // "unused parameter" message from the compiler, which results in
        // compliation errors due to -Werror.
        (void)shaPhrase;
        // Implement SGX-based passphrase generation
        // Replace this with actual generated passphrase
        return "sgx_generated_passphrase";
    }
};

/* ***********************************************************************
 *
 * Name       : TPMPassphraseGenerator
 *
 * Description: TPM passphrase generator (stub). The class interface is
 *              declared in PassphraseGenerator.h. detectTPM() and
 *              generateRandomBytes() are implemented; the other TPM
 *              operations are still stubs that return false. Nothing in
 *              the daemon calls any of them yet.
 *
 * ************************************************************************/
bool TPMPassphraseGenerator::generatePassphrase(string &shaPhrase) {
    // Pretend like shaPhrase is used, to avoid getting the
    // "unused parameter" message from the compiler, which results in
    // compliation errors due to -Werror.
    (void)shaPhrase;
    // Implement TPM-based passphrase generation
    // Replace this with actual generated passphrase
    return "tpm_generated_passphrase";
}

bool TPMPassphraseGenerator::detectTPM() {
    // true only if tpm2_getcap reaches the resource manager (exit 0) within
    // the timeout; "timeout" ends the command with exit 124 otherwise.
    string cmd = string("timeout ") + to_string(TPM_DETECT_TIMEOUT_SECS) +
                 "s tpm2_getcap properties-fixed -T " + TPM_TCTI + " 2>&1";
    FILE *out = popen(cmd.c_str(), "r");
    if (!out) {
        logMsg(LOG_WARNING, "TPM not detected: could not run tpm2_getcap");
        return false;
    }

    // Drain the output (properties-fixed prints a few KB) but keep only the
    // start of it for the failure reason.
    string firstLines;
    char buf[256];
    while (fgets(buf, sizeof(buf), out) != NULL) {
        if (firstLines.size() < 200)
            firstLines.append(buf);
    }
    int status = pclose(out);

    if (status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        logMsg(LOG_INFO, "TPM detected: the TPM resource manager responded");
        return true;
    }

    string reason;
    if (status != -1 && WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 124)
            reason = "timed out after " +
                     to_string(TPM_DETECT_TIMEOUT_SECS) + " seconds";
        else if (code == 127)
            reason = "tpm2_getcap is not installed";
        else
            reason = "tpm2_getcap exit code " + to_string(code);
    } else {
        reason = "tpm2_getcap ended abnormally";
    }
    // Keep the log to one line.
    for (size_t i = 0; i < firstLines.size(); ++i)
        if (firstLines[i] == '\n' || firstLines[i] == '\r')
            firstLines[i] = ' ';
    if (!firstLines.empty())
        reason += ": " + firstLines.substr(0, 160);
    logMsg(LOG_WARNING, "TPM not detected: " + reason);
    return false;
}

bool TPMPassphraseGenerator::unsealPassphrase(string &passphrase) {
    (void)passphrase;
    return false;
}

bool TPMPassphraseGenerator::sealPassphrase(const string &passphrase) {
    (void)passphrase;
    return false;
}

bool TPMPassphraseGenerator::removeNVIndex() {
    return false;
}

bool TPMPassphraseGenerator::nvIndexExists() {
    return false;
}

bool TPMPassphraseGenerator::nvIndexOwnedByUs() {
    return false;
}

bool TPMPassphraseGenerator::runTpmCmd(const string &cmd, string &result,
                                       int timeoutSecs) {
    (void)cmd;
    (void)timeoutSecs;
    result = "";
    return false;
}

bool TPMPassphraseGenerator::generateRandomBytes(string &bytes, int count) {
    return readRandomBytes(bytes, count);
}

bool TPMPassphraseGenerator::defineNVIndex() {
    return false;
}

bool TPMPassphraseGenerator::writeNVIndex(const string &data) {
    (void)data;
    return false;
}

bool TPMPassphraseGenerator::readNVIndex(string &data) {
    data = "";
    return false;
}

void TPMPassphraseGenerator::clearSensitiveString(string &s) {
    ::clearSensitiveString(s);
}


unique_ptr<PassphraseGenerator> PassphraseGeneratorFactory
    ::createPassphraseGenerator(PassphraseMechanism mechanism) {
        switch (mechanism) {
            case HWID_Firmware:
                return std::unique_ptr<LegacyHWIDPassphraseGenerator>(new
                                       LegacyHWIDPassphraseGenerator());
            case HWID_SystemUUID:
                return std::unique_ptr<HWIDSystemUUIDGenerator>(new
                                       HWIDSystemUUIDGenerator());
            case SGX_EncryptedFile:
                return std::unique_ptr<SGXPassphraseGenerator>(new
                                       SGXPassphraseGenerator());
            case TPM_EncryptedFile:
                return std::unique_ptr<TPMPassphraseGenerator>(new
                                       TPMPassphraseGenerator());
            default:
                return std::unique_ptr<HWIDSystemUUIDGenerator>(new
                                       HWIDSystemUUIDGenerator());
        }
}

