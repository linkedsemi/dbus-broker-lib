/*
 * Connection
 */

#include <c-stdaux.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/types.h>
#include "dbus/connection.h"
#include "dbus/message.h"
#include "dbus/protocol.h"
#include "dbus/socket.h"
#include "util/dispatch.h"
#include "util/error.h"
#include "util/user.h"

#if defined(CONFIG_OPENBMC_IPMI_LAT)
/*
 * One-hop D-Bus latency probe (diagnostic, temporary).
 *
 * Splits each D-Bus hop of one LAN IPMI request into three segments by marking
 * the two moments the broker itself is involved in:
 *
 *   <sender writes> | dequeued from sender socket (IN) | routed | queued onto
 *   receiver socket (FWD) | <receiver wakes up and reads>
 *
 * Only messages belonging to xyz.openbmc_project.Ipmi.Server.execute() and its
 * reply are considered; the system carries plenty of unrelated sensor traffic
 * whose marks would otherwise land in the sample slot being timed.
 *
 * The request serial is remembered so that the matching method_return can be
 * told apart from the concurrent replies of sensor polls. See ipmi_lat.c (app)
 * for the consumer side.
 */
void ipmi_lat_brq_in(void);
void ipmi_lat_brq_fwd(void);
void ipmi_lat_brs_in(void);
void ipmi_lat_brs_fwd(void);
void ipmi_lat_brq_wout(void);

enum {
        LAT_MSG_NONE,
        LAT_MSG_REQUEST,
        LAT_MSG_REPLY,
};

/* Serial of the pending execute() call as sent by phosphor-net-ipmid, 0 if none. */
static uint32_t lat_req_serial;

static int lat_classify(Message *message) {
        if (!message)
                return LAT_MSG_NONE;

        if (message->header->type == DBUS_MESSAGE_TYPE_METHOD_CALL) {
                if (!message->parsed && message_parse_metadata(message))
                        return LAT_MSG_NONE;

                if (message->metadata.fields.interface &&
                    message->metadata.fields.member &&
                    !strcmp(message->metadata.fields.interface, "xyz.openbmc_project.Ipmi.Server") &&
                    !strcmp(message->metadata.fields.member, "execute"))
                        return LAT_MSG_REQUEST;

                return LAT_MSG_NONE;
        }

        if ((message->header->type == DBUS_MESSAGE_TYPE_METHOD_RETURN ||
             message->header->type == DBUS_MESSAGE_TYPE_ERROR) &&
            lat_req_serial) {
                if (!message->parsed && message_parse_metadata(message))
                        return LAT_MSG_NONE;

                if (message->metadata.fields.reply_serial == lat_req_serial)
                        return LAT_MSG_REPLY;
        }

        return LAT_MSG_NONE;
}

/* Mark the moment a message was fully dequeued from a client's socket. */
static void lat_probe_in(Message *message) {
        switch (lat_classify(message)) {
        case LAT_MSG_REQUEST:
                lat_req_serial = message_read_serial(message);
                ipmi_lat_brq_in();
                break;
        case LAT_MSG_REPLY:
                ipmi_lat_brs_in();
                break;
        default:
                break;
        }
}

/* Mark the moment the broker actually handed a message to sendmmsg(). */
void connection_lat_probe_written(Message *message) {
        if (lat_classify(message) == LAT_MSG_REQUEST)
                ipmi_lat_brq_wout();
}

/* Mark the moment a message was queued onto a client's outbound socket. */
static void lat_probe_out(Message *message) {
        switch (lat_classify(message)) {
        case LAT_MSG_REQUEST:
                ipmi_lat_brq_fwd();
                break;
        case LAT_MSG_REPLY:
                lat_req_serial = 0;
                ipmi_lat_brs_fwd();
                break;
        default:
                break;
        }
}
#endif /* CONFIG_OPENBMC_IPMI_LAT */

static int connection_init(Connection *c,
                           DispatchContext *dispatch_ctx,
                           DispatchFn dispatch_fn,
                           User *user,
                           int fd) {
        _c_cleanup_(connection_deinitp) Connection *connection = c;
        int r;

        *connection = (Connection)CONNECTION_NULL(*connection);
        socket_init(&connection->socket, user, fd);

#ifdef __ZEPHYR__
        /*
         * On Zephyr, we start with no pending events. Events are only
         * set by poll() when they actually occur.
         */
        r = dispatch_file_init(&connection->socket_file,
                               dispatch_ctx,
                               dispatch_fn,
                               fd,
                               EPOLLHUP | EPOLLIN | EPOLLOUT,
                               EPOLLIN | EPOLLOUT);
#else
        r = dispatch_file_init(&connection->socket_file,
                               dispatch_ctx,
                               dispatch_fn,
                               fd,
                               EPOLLHUP | EPOLLIN | EPOLLOUT,
                               EPOLLIN | EPOLLOUT);
#endif
        if (r)
                return error_fold(r);

        connection = NULL;
        return 0;
}

/**
 * connection_init_server() - XXX
 */
int connection_init_server(Connection *c,
                           DispatchContext *dispatch_ctx,
                           DispatchFn dispatch_fn,
                           User *user,
                           const char *guid,
                           int fd) {
        int r;

        r = connection_init(c,
                            dispatch_ctx,
                            dispatch_fn,
                            user,
                            fd);
        if (r)
                return error_trace(r);

        c->server = true;
        sasl_server_init(&c->sasl_server, user->uid, guid);
        return 0;
}

/**
 * connection_init_client() - XXX
 */
int connection_init_client(Connection *c,
                           DispatchContext *dispatch_ctx,
                           DispatchFn dispatch_fn,
                           User *user,
                           int fd) {
        int r;

        r = connection_init(c,
                            dispatch_ctx,
                            dispatch_fn,
                            user,
                            fd);
        if (r)
                return error_trace(r);

        c->server = false;
        sasl_client_init(&c->sasl_client);
        return 0;
}

/**
 * connection_deinit() - XXX
 */
void connection_deinit(Connection *connection) {
        sasl_client_deinit(&connection->sasl_client);
        sasl_server_deinit(&connection->sasl_server);
        dispatch_file_deinit(&connection->socket_file);
        socket_deinit(&connection->socket);
}

/**
 * connection_get_stats() - XXX
 */
void connection_get_stats(Connection *connection,
                          unsigned int *n_in_bytesp,
                          unsigned int *n_in_fdsp,
                          unsigned int *n_out_bytesp,
                          unsigned int *n_out_fdsp) {
        socket_get_stats(&connection->socket, n_in_bytesp, n_in_fdsp, n_out_bytesp, n_out_fdsp);
}

static int connection_feed_sasl(Connection *connection, const char *input, size_t n_input) {
        const char *output;
        size_t n_output;
        int r;

        /* client SASL allows NULL input as bootstrap */
        c_assert(!connection->server || input);
        c_assert(!connection->authenticated);

        if (connection->server) {
                r = sasl_server_dispatch(&connection->sasl_server, input, n_input, &output, &n_output);
                if (r) {
                        switch (r) {
                        case SASL_E_PROTOCOL_VIOLATION:
                                return CONNECTION_E_SASL_VIOLATION;
                        default:
                                return error_fold(r);
                        }
                }
        } else {
                r = sasl_client_dispatch(&connection->sasl_client, input, n_input, &output, &n_output);
                if (r) {
                        switch (r) {
                        case SASL_E_FAILURE:
                                return CONNECTION_E_SASL_FAILURE;
                        case SASL_E_PROTOCOL_VIOLATION:
                                return CONNECTION_E_SASL_VIOLATION;
                        default:
                                return error_fold(r);
                        }
                }
        }

        connection->authenticated = connection->server ?
                                    sasl_server_is_done(&connection->sasl_server) :
                                    sasl_client_is_done(&connection->sasl_client);

        /*
         * If the SASL exchange triggered an outgoing message, we will queue it
         * on the socket. There're 3 things that might fail:
         *
         *     1) The socket was already closed for output. In that case we
         *        black-hole the message. The trigger of the write-side
         *        shutdown must have already taken care of everything else.
         *
         *     2) The message exceeds the connection quota. Since this is a
         *        self-triggered message, the connection itself is responsible
         *        and thus at fault. We simply close the write-side of the
         *        connection and wait for them to react to it.
         *
         *     3) A fatal error. Just like always, we simply fold it.
         */
        if (output) {
                r = socket_queue_line(&connection->socket, NULL, output, n_output);
                if (!r)
                        dispatch_file_select(&connection->socket_file, EPOLLOUT);
                else if (r == SOCKET_E_QUOTA)
                        connection_shutdown(connection);
                else if (r != SOCKET_E_SHUTDOWN)
                        return error_fold(r);
        }

        return 0;
}

/**
 * connection_open() - XXX
 */
int connection_open(Connection *connection) {
        int r;

        c_assert(socket_is_running(&connection->socket));

        if (!connection->server) {
                /* bootstrap client SASL, this should always succeed */
                r = connection_feed_sasl(connection, NULL, 0);
                if (r)
                        return error_fold(r);
        }

        dispatch_file_select(&connection->socket_file, EPOLLHUP | EPOLLIN);
        return 0;
}

/**
 * connection_shutdown() - XXX
 */
void connection_shutdown(Connection *connection) {
        /*
         * A connection shutdown stops the write-side channel. If that happens
         * after the read-side was already torn down, we must re-select
         * EPOLLHUP so the main-loop of @connection gets woken up again. We
         * know that EPOLLHUP must be signalled, since it is implied by the
         * combination (hup_in && hup_out).
         */
        socket_shutdown(&connection->socket);
        if (!socket_is_running(&connection->socket))
                dispatch_file_select(&connection->socket_file, EPOLLHUP);
}

/**
 * connection_close() - XXX
 */
void connection_close(Connection *connection) {
        socket_close(&connection->socket);
}

/**
 * connection_dispatch() - XXX
 */
int connection_dispatch(Connection *connection, uint32_t events) {
        static const uint32_t interest[] = { EPOLLIN, EPOLLHUP, EPOLLOUT };
        size_t i;
        int r;

        for (i = 0; i < C_ARRAY_SIZE(interest); ++i) {
                if (events & interest[i]) {
                        r = socket_dispatch(&connection->socket, interest[i]);
                        if (!r)
                                dispatch_file_clear(&connection->socket_file, interest[i]);
                        else if (r == SOCKET_E_LOST_INTEREST)
                                dispatch_file_deselect(&connection->socket_file, interest[i]);
                        else if (r == SOCKET_E_PREEMPTED) {
#ifdef __ZEPHYR__
                                /*
                                 * In Zephyr poll implementation, we need to clear the event
                                 * when SOCKET_E_PREEMPTED is returned. Unlike Linux epoll which
                                 * provides fresh events each time, our poll implementation accumulates
                                 * events if not cleared explicitly.
                                 *
                                 * SOCKET_E_PREEMPTED means we successfully read data but there
                                 * might be more. We clear the event here so that the next
                                 * poll will check if there's actually more data available.
                                 */
                                dispatch_file_clear(&connection->socket_file, interest[i]);
#endif
                        } else
                                return error_fold(r);
                }
        }

        return 0;
}

/**
 * connection_dequeue() - XXX
 */
int connection_dequeue(Connection *connection, Message **messagep) {
        _c_cleanup_(message_unrefp) Message *message = NULL;
        const char *input;
        size_t n_input;
        int r;

        if (_c_unlikely_(!connection->authenticated)) {
                do {
                        r = socket_dequeue_line(&connection->socket, &input, &n_input);
                        if (r)
                                return (r == SOCKET_E_EOF) ? CONNECTION_E_EOF : error_fold(r);

                        if (!input) {
                                *messagep = NULL;
                                return 0;
                        }

                        r = connection_feed_sasl(connection, input, n_input);
                        if (r)
                                return error_trace(r);
                } while (!connection->authenticated);
        }

        r = socket_dequeue(&connection->socket, &message);
        if (r) {
                if (r == SOCKET_E_EOF)
                        return CONNECTION_E_EOF;
                else if (r == SOCKET_E_QUOTA)
                        return CONNECTION_E_QUOTA;

                return error_fold(r);
        }

        /* If there is no message pending, return NULL to the caller. */
        if (!message)
                goto exit;

        /*
         * We now dequeued a message from the socket layer. The socket layer
         * only tokenizes messages, and ensures stream integrity. Here in the
         * connection layer, we can verify further properties. We mainly verify
         * the messages do not violate the negotiations that we got from SASL.
         */

        if (fdlist_count(message->fds) > 0) {
                /*
                 * If the message carries FDs, but we never negotiated FD
                 * passing, this constitutes a protocol violation. Reject it
                 * and tell the caller.
                 */
                if (connection->server) {
                        if (_c_unlikely_(!connection->sasl_server.fds_allowed))
                                return CONNECTION_E_UNEXPECTED_FDS;
                } else {
                        /* We always forcibly enable FD-passing as client. */
                }
        }

#if defined(CONFIG_OPENBMC_IPMI_LAT)
        lat_probe_in(message);
#endif

exit:
        *messagep = message;
        message = NULL;
        return 0;
}

/**
 * connection_queue() - XXX
 */
int connection_queue(Connection *connection, User *user, Message *message) {
        int r;

        if (fdlist_count(message->fds) > 0) {
                /*
                 * We must not send messages out that carry FDs, unless FD
                 * passing was successfully negotiated. The negotiation must be
                 * triggered by a client during SASL. Any message following the
                 * negotiation is allowed to carry FDs.
                 *
                 * From an API viewpoint, this is not ideal, since we do not
                 * expose this flag to the caller. However, in case of the
                 * broker it does not matter, since we only ever send messages
                 * when triggered by the client. Hence, we never accidentally
                 * send FDs out, racing a possible pending FD negotiation in
                 * SASL.
                 */
                if (connection->server) {
                        if (_c_unlikely_(!connection->sasl_server.fds_allowed))
                                return CONNECTION_E_UNEXPECTED_FDS;
                } else {
                        /* We always forcibly enable FD-passing as client. */
                }
        }

        r = socket_queue(&connection->socket, user, message);
        if (r == SOCKET_E_QUOTA)
                return CONNECTION_E_QUOTA;
        else if (r == SOCKET_E_SHUTDOWN)
                return 0;
        else if (r)
                return error_fold(r);

#if defined(CONFIG_OPENBMC_IPMI_LAT)
        lat_probe_out(message);
#endif

        dispatch_file_select(&connection->socket_file, EPOLLOUT);
        return 0;
}
