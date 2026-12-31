#pragma once
/* The little of the PSPSDK that the port's logic uses, for the solver's build (tools/solver/sim.cpp has the functions). */
#include <stddef.h>
#include <stdint.h>
typedef int SceUID;
typedef unsigned int SceSize;
typedef long long SceOff;
typedef struct { SceSize size; void *stack; int stackSize; } SceKernelThreadInfo;
#ifdef __cplusplus
extern "C" {
#endif
unsigned int sceKernelGetSystemTimeLow(void);
long long sceKernelGetSystemTimeWide(void);
int sceKernelGetThreadId(void);
int sceKernelReferThreadStatus(SceUID thread, SceKernelThreadInfo *info);
int sceKernelDelayThread(unsigned int us);
void sceKernelExitGame(void);
#define PSP_O_RDONLY 1
#define PSP_O_WRONLY 2
#define PSP_O_CREAT 0x200
#define PSP_O_TRUNC 0x400
#define PSP_O_APPEND 0x100
#define PSP_SEEK_SET 0
#define PSP_SEEK_END 2
SceUID sceIoOpen(const char *path, int flags, int mode);
int sceIoClose(SceUID fd);
int sceIoRead(SceUID fd, void *to, SceSize size);
int sceIoWrite(SceUID fd, const void *from, SceSize size);
SceOff sceIoLseek(SceUID fd, SceOff offset, int whence);
int sceIoRemove(const char *path);
int sceIoRename(const char *from, const char *to);
int sceIoMkdir(const char *path, int mode);
#ifdef __cplusplus
}
#endif
