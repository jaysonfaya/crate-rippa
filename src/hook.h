#pragma once
/* Points every other loaded library's import of `name` at `repl`; *orig gets the function they called before
 * (set it to NULL first). Returns the number of slots changed (0: nothing found, nothing changed). */
int hook_install(const char *name, void *repl, void **orig);
void hook_pin_self(void);
