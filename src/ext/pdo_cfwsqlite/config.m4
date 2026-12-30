PHP_ARG_ENABLE([pdo-cfwsqlite], [whether to enable the cfw SQLite PDO driver],
  [--enable-pdo-cfwsqlite], [no])

if test "$PHP_PDO_CFWSQLITE" != "no"; then
  PHP_NEW_EXTENSION(pdo_cfwsqlite, pdo_cfwsqlite.c, $ext_shared)
  PHP_ADD_EXTENSION_DEP(pdo_cfwsqlite, pdo)
fi
