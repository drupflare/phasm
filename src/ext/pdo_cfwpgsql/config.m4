PHP_ARG_ENABLE([pdo-cfwpgsql], [whether to enable the cfw PostgreSQL PDO driver],
  [--enable-pdo-cfwpgsql], [no])

if test "$PHP_PDO_CFWPGSQL" != "no"; then
  PHP_NEW_EXTENSION(pdo_cfwpgsql, pdo_cfwpgsql.c, $ext_shared)
  PHP_ADD_EXTENSION_DEP(pdo_cfwpgsql, pdo)
fi
