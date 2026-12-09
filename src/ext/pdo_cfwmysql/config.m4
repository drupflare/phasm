PHP_ARG_ENABLE([pdo-cfwmysql], [whether to enable the cfw MySQL PDO driver],
  [--enable-pdo-cfwmysql], [no])

if test "$PHP_PDO_CFWMYSQL" != "no"; then
  PHP_NEW_EXTENSION(pdo_cfwmysql, pdo_cfwmysql.c, $ext_shared)
  PHP_ADD_EXTENSION_DEP(pdo_cfwmysql, pdo)
fi
