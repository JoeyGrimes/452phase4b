/*
 * phase4.c
 * Author: Joe Grimes, Michael Masenheimer
 * This file implements the Phase 4 device drivers for the clock and the terminals,
 * Each device unit has its own driver process, which is the only process that calls waitDevice() on that unit.
 * The drivers talk to the syscall handlers through mailboxes: the clock driver wakes sleeping processes,
 * and each terminal driver buffers input lines for TermRead() and tells TermWrite when the terminal
 * is ready, and each disk driver serves DiskSize/Read/Write reqs in the C-Scan order.
*/

#include <stdio.h>
#include <stdlib.h>
#include "phase1.h"
#include "phase2.h"
#include <string.h>
#include "phase3.h"
#include "phase4.h"
#include "phase3_usermode.h"

typedef struct SleepingProcess{
    int mailBoxID; //1 slot mailbox the brocess blocks until the clock driver wakes it
    int wakeUpTime; // clock cycle count when it will wake
    struct SleepingProcess *next; // previous sleeping process in the chain of sleeping processes

} SleepingProcess;

typedef struct Terminal{
    int write; // mailbox ID used as a lock so only one write happens on this terminal at a time
    int charMbox; // 1 slot mailbox the driver signals whenever the terminal is ready to send a char
    int lineMbox; // mailbox ID holding up to 10 finished input lines
    char lineBuf[MAXLINE]; // the input line currently being typed
    int lineLen; // number of characters in lineBuf so far
} Terminal;

typedef struct Disk{
    int mbox; // 1 slot mailbox
    int numberOfTracks; // filled by driver at startup
    int wakeMbox; //Driver that blocks on when it has no requests
    int currentPos; // track the disk head is on
} Disk;

typedef struct Request{
    int blocked;
    int diskID; // 0 or 1
    void *buffer;
    int track;
    int first;
    int blocks;
    int function; // 0 for write, 1 for read
    int status;
    int mbox; //blocks until
    int numTracks; // this is filled in by the driver for a diskSize request

} Request;

static SleepingProcess sleepTable[MAXPROC];//1 entry per process slot index by pid%MACPROC
static int timePassed = 0; // clock cycles counted so far
static SleepingProcess *sleepHead = NULL;
static int sleepRequests;
static Terminal Terminals[4];
static Disk Disks[2];
static Request Requests[MAXPROC];

/*
 * Name: clockHandler
 * purpose: Clock device driver process. Loops forever calling waitDevice() on the clock
 * Each time it returns the tick count goes up by one, and any sleeping process
 * whose wake up time has been reached is woken by sending to its mailbox
 * Params: void *arg is unused, just put here for the signature
 */
int clockHandler(void *arg){
    int status;
    while(1){
        waitDevice(USLOSS_CLOCK_DEV, 0, &status);
        timePassed++;

        int slot;
        while (MboxCondRecv(sleepRequests, &slot, sizeof(int)) >= 0) {
            sleepTable[slot].next = sleepHead;
            sleepHead = &sleepTable[slot];
        }

        SleepingProcess *prev = NULL;
        SleepingProcess *curr = sleepHead;
        while (curr != NULL){
            SleepingProcess *next = curr->next;
            if (curr->wakeUpTime <= timePassed){
                if (prev == NULL){
                    sleepHead = next;
                } else {
                    prev->next = next;
                }
                curr->next = NULL;
                MboxCondSend(curr->mailBoxID, NULL, 0);
            } else {
                prev = curr;
            }
            curr = next;
        }
    }
    return 0;
}

/*
 * Name: kernelSleep
 * Purpose: This method puts the calling process to sleep for a number of seconds. It records the tick the process
 * should wake at (10 ticks per second), marks it asleep, and blocks on its mailbox until the clock driver wakes it.
 * wakeUpTime is set before isAsleep so the driver never sees a sleeping entry with an old wake time. If the wake up
 * is sent before we reach MboxRecv(), it waits in the mailbox's slot, so it is never lost.
 * Params: int seconds, the number of seconds to sleep
 */
void kernelSleep(int seconds){
    int slot = getpid() % MAXPROC;
    SleepingProcess *spot = &sleepTable[slot];
    spot->wakeUpTime = timePassed + seconds * 10;

    MboxSend(sleepRequests, &slot, sizeof(int));
    MboxRecv(spot->mailBoxID, NULL, 0);
}

/*
 * Name: sleepHandler
 * purpose: syscall handler for SYS_SLEEP.
 * It reads the number of seconds from arg1
 * checks that it is not negative, and sleeps the calling process.
 * Params: USLOSS_Sysargs *args, arg1 is the number of seconds
 * Returns: nothing but arg4 is set to -1 if the seconds are negative, 0 otherwise
 */
void sleepHandler(USLOSS_Sysargs *args){
    int seconds = (int)(long)args->arg1;
    if (seconds < 0){
        args->arg4 = (void *)(long)-1;
        return;
    }
    kernelSleep(seconds);
    args->arg4 = (void *)(long)0;
}

/*
Name: diskHandler
Purpose: The device driver process for one disk. Loops forever serving
1 read or write request at a time. It uses C-SCAN to  choose the next
request, which can be the lowest track at or past the current head, or the lowest
track overall if nothing is ahead of the head. If a request goes past the end of a track,
it looks to the next track and keeps going.

Params: void *arg is the disk unit which can be (0-1)
Returns: it never returns, 0 is here just to match the signature

*/
int diskHandler(void *arg){
    int diskIdx = (int)(long)arg;
    Disk *currDisk = &Disks[diskIdx];
    int status;
    USLOSS_DeviceRequest req;


    while (1){
        Request *closest = NULL; // lowst track at or past the head
        Request *lowest = NULL; // lowst track overall

        // Look through every waiting request for this disk
        for (int i = 0; i < MAXPROC; i++){
            Request *scan = &Requests[i];
            if (scan->blocked && scan->diskID == diskIdx){
                if (scan->function == 2) {
                    closest = scan;
                    break;
                }

                if (lowest == NULL || scan->track < lowest->track){
                    lowest = scan;
                }
                if (scan->track >= currDisk->currentPos &&
                    (closest == NULL || scan->track < closest->track)){
                    closest = scan;
                }
            }
        }

        // if nothing is ahead of th  head, we wrap around to the lower track
        Request *currReq = lowest;
        if (closest != NULL){
            currReq = closest;
        }

        // No requests, so block until 1 arrives then scan again
        if (currReq == NULL){
            MboxRecv(currDisk->wakeMbox, NULL, 0);
            continue;
        }

        if (currReq->function == 2){
            req.opr  = USLOSS_DISK_TRACKS;
            req.reg1 = &currReq->numTracks;
            req.reg2 = NULL;
            USLOSS_DeviceOutput(USLOSS_DISK_DEV, diskIdx, &req);
            waitDevice(USLOSS_DISK_DEV, diskIdx, &status);
            currReq->blocked = 0;
            MboxSend(currReq->mbox, NULL, 0);
            continue;
        }

        // Move the head to the reqs starting track
        req.opr  = USLOSS_DISK_SEEK;
        req.reg1 = (void *)(long)currReq->track;
        req.reg2 = NULL;

        USLOSS_DeviceOutput(USLOSS_DISK_DEV, diskIdx, &req);
        waitDevice(USLOSS_DISK_DEV, diskIdx, &status);
        if (status == USLOSS_DEV_ERROR){
            // Case for if the seek failed, rport the error and don't transfer anything
            currReq->status = status;
            currReq->blocked = 0;
            MboxSend(currReq->mbox, NULL, 0);
            continue;
        }

        int curTrack = currReq->track;
        int curBlock = currReq->first;

        // Transfering each block
        for (int j = 0; j < currReq->blocks; j++){
            
            if (curBlock == 16){
                // We are past the last block of this track, so look to the next one
                req.opr = USLOSS_DISK_SEEK;
                req.reg1 = (void *)(long)(curTrack + 1);
                req.reg2 = NULL;
                USLOSS_DeviceOutput(USLOSS_DISK_DEV, diskIdx, &req);
                waitDevice(USLOSS_DISK_DEV, diskIdx, &status);

                if (status == USLOSS_DEV_ERROR) {
                    // Ran off the end of th  disk or the seek failed, stop here
                    currReq->status = status;
                    break;
                }
                curTrack++;
                curBlock = 0;
            }

            // read or write one block, each block is 512 bytes further into the buffer
            req.opr  = (currReq->function == 0) ? USLOSS_DISK_WRITE : USLOSS_DISK_READ;
            req.reg1 = (void *)(long)curBlock;
            req.reg2 = (char *)currReq->buffer + (j * 512);
            USLOSS_DeviceOutput(USLOSS_DISK_DEV, diskIdx, &req);
            waitDevice(USLOSS_DISK_DEV, diskIdx, &status);

            // stop at the first error seen
            if (status == USLOSS_DEV_ERROR){
                currReq->status = status;
                break;
            }
            curBlock++;
        }

        
        currDisk->currentPos = curTrack;
        // Save the head position, take the req out of the queue and wake the caller
        currReq->blocked = 0;
        MboxSend(currReq->mbox, NULL, 0);
    }
    return 0;
}

/*
 * Name: handle_one_terminal_interrupt
 * Purpose: This method handles one status value from a terminal. If a character arrived, it is added to the
 * current line, and a finished line (newline or MAXLINE characters) is sent to the terminal's line mailbox;
 * lines past the 10th are dropped. If the terminal is ready to send, the driver signals the character
 * mailbox so a waiting writer can send its next character. Both are checked because one status can report both at once
 * int status, the status register value returned by waitDevice()
 * Returns: None
 */
void handle_one_terminal_interrupt(int unit, int status){
    Terminal *currTerminal = &Terminals[unit];

    if (USLOSS_TERM_STAT_RECV(status) == USLOSS_DEV_BUSY) {
        char theChr = USLOSS_TERM_STAT_CHAR(status);
        currTerminal->lineBuf[currTerminal->lineLen] = theChr;
        currTerminal->lineLen++;

        if (theChr == '\n' || currTerminal->lineLen == MAXLINE) {
            MboxCondSend(currTerminal->lineMbox, currTerminal->lineBuf, currTerminal->lineLen);
            currTerminal->lineLen = 0;
        }
    }

    if (USLOSS_TERM_STAT_XMIT(status) == USLOSS_DEV_READY) {
        MboxCondSend(currTerminal->charMbox, NULL, 0);
    }
}

/*
 * name: terminalInterruptHandler
 * purpose: This method is the device driver process for one terminal.
 * It first turns on receive and transmit interrupts for its terminal
 * then loops forever calling waitDevice() and handling each status it gets
 * Params: void *arg, the terminal unit which is (0-3)
 */
int terminalInterruptHandler(void *arg){
    int unit = (int)(long)arg;
    int status;
    USLOSS_DeviceOutput(USLOSS_TERM_DEV, unit, (void*)(long)(0x2 | 0x4));
    while (1){
        waitDevice(USLOSS_TERM_DEV, unit, &status);
        handle_one_terminal_interrupt(unit, status);
    }
    return 0;
}

/*
 * Name: kernelWrite
 * Purpose: This method writes a buffer to a terminal atomically. It takes the terminal's write lock so no other
 * write can mix in, then hands the characters to the driver one at a time through the terminal's 1 slot
 * character mailbox. Each send blocks until the driver has taken the previous character, so this returns once
 * the last character has been handed off.
 * Params: char *buffer, the characters to write
 *         int bufferSize, the number of characters to write
 *         int unitID, the terminal unit (0-3)
 * Returns: The number of characters written, or 0 if there was nothing to write
 */
int kernelWrite(char* buffer, int bufferSize, int unitID){
    if (bufferSize <= 0 || unitID > 3 || unitID < 0){
        return 0;
    }

    Terminal *currTerminal = &Terminals[unitID];

    MboxSend(currTerminal->write, NULL, 0);
    for (int i = 0; i < bufferSize; i++){
        int st;
        while (1){
            if (USLOSS_DeviceInput(USLOSS_TERM_DEV, unitID, &st) == USLOSS_DEV_OK &&
                USLOSS_TERM_STAT_XMIT(st) == USLOSS_DEV_READY){
                break;
            }
            MboxRecv(currTerminal->charMbox, NULL, 0);
        }
        int cr_val = 0x1 | 0x2 | 0x4 | ((unsigned char)buffer[i] << 8);
        USLOSS_DeviceOutput(USLOSS_TERM_DEV, unitID, (void*)(long)cr_val);
    }
    MboxRecv(currTerminal->write, NULL, 0);
    return bufferSize;
}

/*
 * Name: termWriteHandler
 * Purpose:yscall handler for SYS_TERMWRITE. It reads and validates
 * the arguments and writes the buffer to the terminal.
 * Params: USLOSS_Sysargs *args, arg1 is the buffer,
 * arg2 is its length, arg3 is the terminal unit
 * Returns: Nothing, but arg2 is set to the number of
 * characters written, arg4 is set to -1 if the arguments are
 * invalid, 0 otherwise
 */
void termWriteHandler(USLOSS_Sysargs *args){
    char *buffer   = (char *)args->arg1;
    int bufferSize = (int)(long)args->arg2;
    int unitID     = (int)(long)args->arg3;

    if (buffer == NULL || bufferSize < 0 || unitID < 0 || unitID > 3){
        args->arg2 = (void *)(long)0;
        args->arg4 = (void *)(long)-1;
        return;
    }

    int written = kernelWrite(buffer, bufferSize, unitID);
    args->arg2 = (void *)(long)written;
    args->arg4 = (void *)(long)0;
}

/*
 * Name: kernelRead
 * purpose: reads one line from a terminal and blocks until a full line
 * is available, receiving it into a full size buffer first, Then it copies
 * as many characters as fit into the caller's buffer
 * Params: char *buffer, where to copy the line, int bufferSize, the size of the caller's
 * buffer and int unitID, the terminal unit which can be(0-3)
 * Returns: The number of characters copied into buffer
 */
int kernelRead(char *buffer, int bufferSize, int unitID) {
    //recieve into a full linesize first, because maybe the caller's buffer is smaller

    char line[MAXLINE];
    int len = MboxRecv(Terminals[unitID].lineMbox, line, MAXLINE);
    if (len < 0) {
        return 0;
    }

    if (len > bufferSize) {
        len = bufferSize;
    }
    memcpy(buffer, line, len);
    return len;
}

/*
 * name: termReadHandler
 * Purpose: syscall handler for SYS_TERMREAD. It reads
 * and validatesa the arguments and reads one line from the terminal.
 * params: USLOSS_Sysargs *args, arg1 is the buffer, arg2 is its size, arg3 is the terminal unit
 * Returns: nothign, but arg2 is set to the number of characters read, arg4 is set to -1 if
 *  the arguments are invalid 0 otherwise
 */
void termReadHandler(USLOSS_Sysargs *args){
    char *buffer = (char *)args->arg1;
    int bufferSize = (int)(long)args->arg2;
    int unitID = (int)(long)args->arg3;

    if (buffer == NULL || bufferSize <= 0 || unitID < 0 || unitID > 3) {
        args->arg2 = (void *)(long)0;
        args->arg4 = (void *)(long)-1;
        return;
    }

    int read = kernelRead(buffer, bufferSize, unitID);
    args->arg2 = (void *)(long)read;
    args->arg4 = (void *)(long)0;
}


/*
Name: kernelDiskSize
Purpose: fetches the size of a disk. It queues a DiskSize request for the disk's
driver, which reads the track count from the disk, and blocks until the driver is done

Params: int disk is th  disk unit (0-1)
long *sectorSize, set to the number of bytes in a block
long *blocksPerTrack set to the number of blocks within a track
long *numTracks is set to the number of tracks on th  disk

Returns: None
*/
void kernelDiskSize(int disk, long *sectorSize, long *blocksPerTrack, long *numTracks){

    // This waits until disk driver has the track count, and puts the message back for the next caller
    Request *req = &Requests[getpid() % MAXPROC];
    req->diskID = disk;
    req->function = 2;
    req->status = 0;
    req->blocked = 1;
    MboxCondSend(Disks[disk].wakeMbox, NULL, 0);
    MboxRecv(req->mbox, NULL, 0);

    *sectorSize = 512;
    *blocksPerTrack = 16;
    *numTracks = req->numTracks;
}

/*
Name: diskSizeHandler
Purpose: system call handler for SYS_DISKSIZE. first checks the disk unit and
looks up the size of that disk.

Params: USLOSS_Sysargs *args, arg1 is the disk unit which can be (0-1)
Returns nothing but we set args 1-4.

arg1 is set to the block size in bytes
arg2 is set to the blocks per track
arg3 is set number of tracks
arg4 is set to -1 or 0 depending on disk unit validity

Returns: None
*/
void diskSizeHandler(USLOSS_Sysargs *args){
    int disk = (int)(long)args->arg1;

    if (disk != 0 && disk != 1){
        // Only disks 0 and 1 exist
        args->arg4 = (void *)(long)-1;
        return;
    }

    long sectorSize, blocksPerTrack, numTracks;
    kernelDiskSize(disk, &sectorSize, &blocksPerTrack, &numTracks);

    // pass results back to user through syscall args
    args->arg1 = (void *)(long)sectorSize;
    args->arg2 = (void *)(long)blocksPerTrack;
    args->arg3 = (void *)(long)numTracks;
    args->arg4 = (void *)(long)0;
}

/*
Name: kernelDiskOp
Purpose: Performs one disk read or write. It fills in the calling process's entry
in the request table, then wakes the disk's driver and blocks until the driver is done
with the request

Params: 
void *diskBuffer is the memory to read into or write from
int secotors is th  number of blocks to transfer
int track is the starting track
int first, the starting block in that track
int disk, the disk unit (0-1)
int function, 0 for write and 1 for read

Returns 0 if the transfer worked and returns the disk status otherwide
*/
int kernelDiskOp(void *diskBuffer, int sectors, int track, int first, int disk, int function){

    //each process to have its own entry, since one request at a time
    Request *req = &Requests[getpid() % MAXPROC];

    req->diskID = disk;
    req->buffer = diskBuffer;
    req->track = track;
    req->first = first;
    req->blocks = sectors;
    req->function = function;
    req->status = 0;
    req->blocked = 1;
    MboxCondSend(Disks[disk].wakeMbox, NULL, 0);

    //block until the driver finishes THIS request
    MboxRecv(req->mbox, NULL, 0);

    return req->status;
}

/*
Name: diskReadHandler
Purpose: syscall handler for SYS_DISKREAD. it validates arguments and reads
blocks from disk into the buffer.

Params:
USLOSS_Sysargs *args:
arg1 is the buffer
arg2 is th  number of blocks
arg3 is the starting track
arg4 is the starting block
arg5 is the disk unit which can be (0-1)

Returns nothing but sets arg1 or arg4 depending on the validitiy of the input and 
if the transfer was successful

*/
void diskReadHandler(USLOSS_Sysargs *args){

    void *diskBuffer = args->arg1;
    int sectors = (int)(long)args->arg2;
    int track = (int)(long)args->arg3;
    int first = (int)(long)args->arg4;
    int disk = (int)(long)args->arg5;

    if (diskBuffer == NULL || sectors <= 0 || track < 0 || first < 0 || first > 15 || disk < 0 || disk > 1){
        // checking for bad arguments.
        args->arg4 = (void *)(long)-1;
        return;
    }

    // This is the last argument, 1 means read
    int status = kernelDiskOp(diskBuffer, sectors, track, first, disk, 1);
    args->arg1 = (void *)(long)status;
    args->arg4 = (void *)(long)0;

}

/*
Name: diskWriteHandler
Purpose: syscall handler for SYS_DISKWRITE. validates the arguments and writes blocks
from the buffer to the disk.

Params: USLOSS_Sysargs *args:
arg1 is the buffer
arg2 is the number of blocks
arg3 is the starting track
arg4 is the starting block
arg5 is the disk unit which van be (0-1)

Returns: Nothing but args 4 and 1 are set depending on if th  transfer worked
or the validity of the arguments
*/
void diskWriteHandler(USLOSS_Sysargs *args){
    void *diskBuffer = args->arg1;
    int sectors = (int)(long)args->arg2;
    int track = (int)(long)args->arg3;
    int first = (int)(long)args->arg4;
    int disk = (int)(long)args->arg5;

    if (diskBuffer == NULL || sectors <= 0 || track < 0 || first < 0 || first > 15 || disk < 0 || disk > 1){
        // Make sure arguments are valid
        args->arg4 = (void *)(long)-1;
        return;
    }
    int status = kernelDiskOp(diskBuffer, sectors, track, first, disk, 0);
    // arg4 is 0 even if the disk failed since the args were valid, disk err goes in arg1
    args->arg1 = (void *)(long)status;
    args->arg4 = (void *)(long)0;
}
/*
 * Name: phase4_init
 * Purpose: sets up Phase 4 before any processes run.
 * It creates a sleep mailbox for every process slot, creates the write
 * lock, write done, and input line mailboxes for each terminal
 */
void phase4_init() {

    for (int i = 0; i < MAXPROC; i++){
        sleepTable[i].mailBoxID = MboxCreate(1, 0);
    }
    sleepRequests = MboxCreate(MAXPROC, sizeof(int));

    for (int i = 0; i < 4; i++){
        Terminals[i].write = MboxCreate(1, 0);
        Terminals[i].charMbox = MboxCreate(1, 0);
        Terminals[i].lineMbox = MboxCreate(10, MAXLINE);
        Terminals[i].lineLen = 0;
    }

    for (int i = 0; i < 2; i++){
        Disks[i].mbox = MboxCreate(1, 0);
        Disks[i].numberOfTracks = 0;
        Disks[i].wakeMbox = MboxCreate(1,0);
        Disks[i].currentPos = 0;
    }

    for (int i = 0; i < MAXPROC; i++){
        Requests[i].blocked= 0;
        Requests[i].mbox = MboxCreate(1, 0);
        Requests[i].status = 0;
    }


    systemCallVec[SYS_SLEEP] = sleepHandler;
    systemCallVec[SYS_TERMREAD] = termReadHandler;
    systemCallVec[SYS_TERMWRITE] = termWriteHandler;


    systemCallVec[SYS_DISKSIZE] = diskSizeHandler;
    systemCallVec[SYS_DISKREAD] = diskReadHandler;
    systemCallVec[SYS_DISKWRITE] = diskWriteHandler;
}

/*
 * Name: phase4_start_service_processes
 * Purpose: starts the Phase 4 device driver processes,
 * one for the clock and one for each of the 4 terminals, and one for each of the 2 disks
 * They run at priority 2, so a driver runs ahead of the user process
 */
void phase4_start_service_processes(void){
    spork("clockHandler", clockHandler, NULL, USLOSS_MIN_STACK, 2);
    char processName[24];
    for (int i = 0; i < 4; i++){
        snprintf(processName, sizeof(processName), "Terminal%d", i);
        spork(processName, terminalInterruptHandler, (void *)(long)i, USLOSS_MIN_STACK, 2);
    }
    for (int i = 0; i < 2; i++){
        snprintf(processName, sizeof(processName), "Disk%d", i);
        spork(processName, diskHandler, (void *)(long)i, USLOSS_MIN_STACK, 2);
    }
}

