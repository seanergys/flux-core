pkglib_LTLIBRARIES = mig-broker-mod.la

mig_broker_mod_la_SOURCES = \
    mig-broker-mod.c

mig_broker_mod_la_CPPFLAGS = \
	-I$(top_srcdir) \
    -I$(top_srcdir)/src/include \
    -I$(top_builddir)/src/include \
    -I$(top_srcdir)/src/common/libidset \
    $(FLUX_CORE_CFLAGS) \
    $(JANSSON_CFLAGS)

mig_broker_mod_la_LIBADD = \
    $(top_srcdir)/src/common/libidset/libidset.la \
    $(FLUX_CORE_LIBS) \
    $(JANSSON_LIBS)

mig_broker_mod_la_LDFLAGS = -module -avoid-version -shared
