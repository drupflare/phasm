#ifndef PHP_CFWLINK_H
#define PHP_CFWLINK_H

/* A static build includes this header from main/internal_functions*.c and needs the module pointer
 * from it. It must exist BEFORE configure runs, the same reason src/ext/cfwpark has one. */
extern zend_module_entry cfwlink_module_entry;
#define phpext_cfwlink_ptr &cfwlink_module_entry

#endif
