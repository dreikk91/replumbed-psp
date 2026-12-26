#pragma once
typedef struct { unsigned short year, month, day, hour, minute, second; unsigned int microsecond; } ScePspDateTime;
extern "C" int sceRtcGetCurrentClockLocalTime(ScePspDateTime *t);
extern "C" int sceRtcGetDayOfWeek(int year, int month, int day);
