#ifndef PHP_PDO_CFWSQLITE_H
#define PHP_PDO_CFWSQLITE_H

/* A static build includes this header from main/internal_functions*.c and needs the module pointer
 * from it. It must exist BEFORE configure runs, the same reason src/ext/cfwpark has one. */
extern zend_module_entry pdo_cfwsqlite_module_entry;
#define phpext_pdo_cfwsqlite_ptr &pdo_cfwsqlite_module_entry

#endif
