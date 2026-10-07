PHP_ARG_ENABLE([fiberio],
  [whether to enable fiberio support],
  [AS_HELP_STRING([--enable-fiberio],
    [Enable fiberio support])],
  [no])

if test "$PHP_FIBERIO" != "no"; then
  AC_DEFINE(HAVE_FIBERIO, 1, [ Have fiberio support ])
  PHP_NEW_EXTENSION(fiberio, fiberio.c fiberio_socket.c, $ext_shared,, -DZEND_ENABLE_STATIC_TSRMLS_CACHE=1)
  PHP_ADD_EXTENSION_DEP(fiberio, openssl, true)
fi
