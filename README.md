The tests (00, 01, 002 and 23) are failing the autograder tests, but it is because
of timing differences that are out of our control.

They differ only in the printed Sleep time, but the output is the expected order

Sleep(n) waits for 10 times n wakeups of the clock driver, where each wakeup is
~100 ms but not exactly. Also, each wakeup spans around 5 or 6 of our 20 ms clock
interrupts. So the full sleep time depends on the CPU of the whole system, and this varied by machines and systems. WE're seeing about 109 to 113ms for the expected output range

also note that test02 passed on one submission and failed on the next with only comment changes
between them, so these results can sometimes vary from run to run
