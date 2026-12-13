/* cleanroom/desktop/server_help.h - help texts of opensvr. */
#ifndef OPENLNK_DESKTOP_SERVER_HELP_H
#define OPENLNK_DESKTOP_SERVER_HELP_H

#include <stdio.h>

/* Two-line usage hint (printed to stderr when opensvr gets no arguments). */
void server_help_print_short_usage(FILE *out);

/* Complete --help text. */
void server_help_print_full(FILE *out);

#endif /* OPENLNK_DESKTOP_SERVER_HELP_H */
