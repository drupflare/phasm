PHP_ARG_ENABLE([cfwlink], [whether to enable the cfw link], [--enable-cfwlink], [no])

if test "$PHP_CFWLINK" != "no"; then
  PHP_NEW_EXTENSION(cfwlink, cfwlink.c, $ext_shared)
fi
