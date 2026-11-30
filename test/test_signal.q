#!/usr/bin/env qore
%modern

# handles SIGTERM: prints "ready" once its handler is installed, and exits with 0 after the handler has run, which
# prints "SIGTERM received"; it exits with 2 if no SIGTERM arrives in the time limit
Counter received(1);

set_signal_handler(SIGTERM, sub (int sig) {
    stdout.print("SIGTERM received\n");
    received.dec();
});

# the parent sends the signal only after it has read this line
stdout.print("ready\n");

if (received.waitForZero(120s)) {
    exit(2);
}

exit(0);
