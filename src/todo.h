#ifndef MOINK_TODO_H
#define MOINK_TODO_H

#include <stddef.h>

#define TODO_DOC_MAX 1536

void todo_init(void);
const char *todo_get_doc(void);
int todo_set_doc(const char *data, size_t len, char *err_msg, size_t err_cap);

#endif /* MOINK_TODO_H */
