#ifndef PHP_PDO_CFWMYSQL_H
#define PHP_PDO_CFWMYSQL_H

/* A static build includes this header from main/internal_functions*.c and needs the module pointer
 * from it. It must exist BEFORE configure runs, the same reason src/ext/cfwpark has one. */
extern zend_module_entry pdo_cfwmysql_module_entry;
#define phpext_pdo_cfwmysql_ptr &pdo_cfwmysql_module_entry

#endif
