PHP_ARG_ENABLE([fiberio],
  [whether to enable fiberio support],
  [AS_HELP_STRING([--enable-fiberio],
    [Enable fiberio support])],
  [no])

PHP_ARG_WITH([fiberio-openssl],
  [for OpenSSL (TLS) support in fiberio],
  [AS_HELP_STRING([[--with-fiberio-openssl[=DIR]]],
    [fiberio: TLS on hooked tcp:// streams through OpenSSL >= 1.1.1. Found
    with pkg-config by default (plus Homebrew openssl@3 on macOS); DIR is an
    OpenSSL prefix. Use --without-fiberio-openssl to build without TLS])],
  [auto],
  [no])

if test "$PHP_FIBERIO" != "no"; then
  AC_DEFINE(HAVE_FIBERIO, 1, [ Have fiberio support ])
  PHP_NEW_EXTENSION(fiberio, fiberio.c fiberio_socket.c fiberio_tls.c fiberio_sleep.c fiberio_dns.c, $ext_shared,, -DZEND_ENABLE_STATIC_TSRMLS_CACHE=1)
  PHP_ADD_EXTENSION_DEP(fiberio, openssl, true)

  dnl DNS lookups run getaddrinfo() in detached helper threads; the shared
  dnl object pins itself with dladdr()/dlopen() at shutdown.
  PHP_CHECK_LIBRARY([pthread], [pthread_create],
    [PHP_ADD_LIBRARY([pthread],, [FIBERIO_SHARED_LIBADD])])
  PHP_CHECK_LIBRARY([dl], [dladdr],
    [PHP_ADD_LIBRARY([dl],, [FIBERIO_SHARED_LIBADD])])

  if test "$PHP_FIBERIO_OPENSSL" != "no"; then
    fiberio_pkg_config_path_save=$PKG_CONFIG_PATH
    fiberio_openssl_paths=

    if test "$PHP_FIBERIO_OPENSSL" != "yes" && test "$PHP_FIBERIO_OPENSSL" != "auto"; then
      dnl An explicit prefix.
      fiberio_openssl_paths="$PHP_FIBERIO_OPENSSL/lib/pkgconfig:$PHP_FIBERIO_OPENSSL/lib64/pkgconfig"
    elif command -v brew >/dev/null 2>&1; then
      dnl macOS: Homebrew's openssl@3 is keg-only, so pkg-config may not see it.
      fiberio_brew_openssl=`brew --prefix openssl@3 2>/dev/null`
      if test -n "$fiberio_brew_openssl" && test -d "$fiberio_brew_openssl/lib/pkgconfig"; then
        fiberio_openssl_paths="$fiberio_brew_openssl/lib/pkgconfig"
      fi
    fi

    if test -n "$fiberio_openssl_paths"; then
      PKG_CONFIG_PATH="$fiberio_openssl_paths${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
      export PKG_CONFIG_PATH
    fi

    PKG_CHECK_MODULES([FIBERIO_OPENSSL], [openssl >= 1.1.1],
      [fiberio_openssl_found=yes],
      [fiberio_openssl_found=no])

    PKG_CONFIG_PATH=$fiberio_pkg_config_path_save
    export PKG_CONFIG_PATH

    if test "$fiberio_openssl_found" = "yes"; then
      PHP_EVAL_LIBLINE([$FIBERIO_OPENSSL_LIBS], [FIBERIO_SHARED_LIBADD])
      PHP_EVAL_INCLINE([$FIBERIO_OPENSSL_CFLAGS])
      AC_DEFINE([HAVE_FIBERIO_OPENSSL], [1], [Define to 1 if fiberio is built with OpenSSL (TLS) support.])
    elif test "$PHP_FIBERIO_OPENSSL" = "auto"; then
      AC_MSG_WARN([OpenSSL >= 1.1.1 not found with pkg-config: fiberio is built without TLS])
    else
      AC_MSG_ERROR([OpenSSL >= 1.1.1 not found with pkg-config (--with-fiberio-openssl=$PHP_FIBERIO_OPENSSL)])
    fi
  fi

  PHP_SUBST([FIBERIO_SHARED_LIBADD])
fi
