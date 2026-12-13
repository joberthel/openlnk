/* cleanroom/desktop/client_help.h
 *
 * Help texts of openlnk: the full --help, the short usage shown when no
 * arguments are given, and per-command help. The command table is shared by
 * the command line (`openlnk <command> --help`, `openlnk help <command>`) and
 * the interactive shell (`help`, `help <command>`), so each text exists once.
 */
#ifndef OPENLNK_DESKTOP_CLIENT_HELP_H
#define OPENLNK_DESKTOP_CLIENT_HELP_H

#include <stdio.h>

/* Two-line usage hint (printed to stderr when openlnk gets no arguments). */
void client_help_print_short_usage(FILE *out);

/* Complete --help text: commands, options, examples, advanced options, exit status. */
void client_help_print_full(FILE *out);

/* Usage, description and examples of one command (or alias such as "dir").
 * in_shell selects the interactive-shell form of the usage and examples.
 * Returns 1 if the command exists, 0 if it is unknown (nothing printed). */
int client_help_print_command(FILE *out, const char *name, int in_shell);

/* The `help` listing of the interactive shell. */
void client_help_print_shell_overview(FILE *out);

#endif /* OPENLNK_DESKTOP_CLIENT_HELP_H */
