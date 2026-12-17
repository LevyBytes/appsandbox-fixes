#ifndef ASB_DISK_SHRINK_H
#define ASB_DISK_SHRINK_H

/* Queued requests expire with the host session. Persist the exclusion
   before dispatch, never a command that could be replayed after restart. */
enum {
    SHRINK_IDLE, SHRINK_QUEUED, SHRINK_WORKING, SHRINK_READY,
    SHRINK_VERIFY, SHRINK_VERIFIED, SHRINK_CANCEL, SHRINK_HELD,
    SHRINK_OLD_AGENT, SHRINK_FAILED, SHRINK_INTERRUPTED, SHRINK_UNKNOWN,
    SHRINK_VERIFY_FAILED, SHRINK_REPORTED
};

/* Only fixed status codes and bounded integers cross the agent channel.
   No guest text is passed to the host UI. See disk-resize.ps1 for exit codes. */
enum {
    DISK_OK = 0, DISK_LAYOUT = 11, DISK_HEALTH = 12, DISK_QUERY = 13,
    DISK_RESIZE = 14, DISK_VERIFY = 15, DISK_CHANGED = 16,
    DISK_MARKER = 17, DISK_BUSY = 18, DISK_SCRIPT = 19,
    DISK_LIMIT = 20, DISK_MFT = 21, DISK_PAGEFILE = 22, DISK_USN = 23,
    DISK_PREPARED = 24, DISK_HELD = 25, DISK_VERIFIED = 26,
    DISK_CANCELED = 27, DISK_SCAN_FAILED = 29, DISK_SAVE_FAILED = 30
};
#define DISK_RESTORE_PLAN 1
#define DISK_VERIFY_PLAN 2
#define DISK_RESULT_BASE 100000
#define DISK_MAX_GIB 65536
#define DISK_MIN_GIB 64

#endif
