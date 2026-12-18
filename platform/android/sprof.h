/* Sampling profiler for the game thread (debug.sasr.sprof=HZ); see sprof.c. */
#pragma once

/* Arm the profiler on the calling thread (call from the game thread). 0 = not started. */
int sasr_sprof_start(int hz);
/* Write the PC histogram to path; reset = start a new window. Returns the unique PC count. */
int sasr_sprof_dump(const char *path, int reset);
