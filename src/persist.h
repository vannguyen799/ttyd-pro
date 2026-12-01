#ifndef TTYD_PERSIST_H
#define TTYD_PERSIST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// --persist: PTY sessions that outlive the WebSocket that started them.
//
// A session is a process plus a ring buffer of its recent output, kept in a
// registry by name. WebSocket clients attach to a session and detach from it;
// closing the last one leaves the process running until --persist-idle reaps
// it. See persist.c for the lifecycle and the flow-control rules.

struct pss_tty;

// Longest session name; anything past it is cut, like ttyd-session.sh does.
#define PERSIST_NAME_MAX 64

// Attach a client that has just authenticated, creating (or, for `restart`,
// recreating) the session its URL names. False when no process could be
// started; the caller closes the connection.
bool persist_attach(struct pss_tty *pss, uint16_t columns, uint16_t rows);

// The client is going away. The session lives on.
void persist_detach(struct pss_tty *pss);

// LWS_CALLBACK_SERVER_WRITEABLE for an initialized client: send the next chunk
// of output. Returns what callback_tty should return.
int persist_writable(struct pss_tty *pss);

void persist_input(struct pss_tty *pss, const char *data, size_t len);
void persist_resize(struct pss_tty *pss, uint16_t columns, uint16_t rows);
void persist_pause(struct pss_tty *pss, bool paused);

// Name of the session the client is attached to, NULL before it attached.
const char *persist_session_name(struct pss_tty *pss);

// GET /sessions: a JSON array describing every live session. Caller frees.
char *persist_list_json(void);

// Kill every session (--once / --exit-no-conn). Returns how many processes are
// still to report their exit.
int persist_kill_all(void);

#endif  // TTYD_PERSIST_H
