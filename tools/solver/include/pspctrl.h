#pragma once
typedef struct { unsigned int TimeStamp, Buttons; unsigned char Lx, Ly, Rsrv[6]; } SceCtrlData;
enum { PSP_CTRL_SELECT = 1, PSP_CTRL_START = 8, PSP_CTRL_UP = 0x10, PSP_CTRL_RIGHT = 0x20, PSP_CTRL_DOWN = 0x40, PSP_CTRL_LEFT = 0x80,
       PSP_CTRL_LTRIGGER = 0x100, PSP_CTRL_RTRIGGER = 0x200, PSP_CTRL_TRIANGLE = 0x1000, PSP_CTRL_CIRCLE = 0x2000,
       PSP_CTRL_CROSS = 0x4000, PSP_CTRL_SQUARE = 0x8000, PSP_CTRL_MODE_ANALOG = 1 };
extern "C" int sceCtrlSetSamplingCycle(int cycle);
extern "C" int sceCtrlSetSamplingMode(int mode);
extern "C" int sceCtrlPeekBufferPositive(SceCtrlData *pad, int count);
