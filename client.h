/* client.h - terminal client: connection + request helpers and menu functions */
#ifndef CLIENT_H
#define CLIENT_H

#include "common.h"

/* ---- network helpers ---- */
int   connect_to_server(const char *host, const char *port);   /* socket() + connect(); -1 on failure */
char *send_request(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
                          /* build request, send one frame, wait for one frame; exits if connection lost */

/* ---- menus (each runs until the user leaves it) ---- */
void auth_menu(void);        /* Register / Login / Exit        */
void customer_menu(void);    /* shopping menu after customer login */
void admin_menu(void);       /* administrator menu                  */

#endif
