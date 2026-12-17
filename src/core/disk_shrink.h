#ifndef ASB_DISK_SHRINK_H
#define ASB_DISK_SHRINK_H

/* A request lives on the host only for the current application session.
   The guest independently holds its partition boundary across service and
   machine restarts until the container matches or the owner cancels. */
enum {
    SHRINK_IDLE, SHRINK_QUEUED, SHRINK_WORKING, SHRINK_READY,
    SHRINK_VERIFY, SHRINK_VERIFIED, SHRINK_CANCEL, SHRINK_HELD,
    SHRINK_OLD_AGENT, SHRINK_FAILED, SHRINK_INTERRUPTED
};

/* Only fixed status codes and bounded integers cross the agent channel.
   No guest text is passed to the host UI. See disk_resize.h for exit codes. */
enum {
    DISK_OK = 0, DISK_LAYOUT = 11, DISK_HEALTH = 12, DISK_QUERY = 13,
    DISK_RESIZE = 14, DISK_VERIFY = 15, DISK_CHANGED = 16,
    DISK_MARKER = 17, DISK_BUSY = 18, DISK_SCRIPT = 19,
    DISK_LIMIT = 20, DISK_MFT = 21, DISK_PAGEFILE = 22, DISK_USN = 23,
    DISK_PREPARED = 24, DISK_HELD = 25, DISK_VERIFIED = 26,
    DISK_CANCELED = 27, DISK_SCAN_FAILED = 29
};
#define DISK_RESULT_BASE 100000
#define DISK_MAX_GIB 65536
#define DISK_MIN_GIB 64

#endif
