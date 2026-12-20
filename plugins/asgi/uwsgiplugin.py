try:
    from distutils import sysconfig
    paths = [
        sysconfig.get_python_inc(),
        sysconfig.get_python_inc(plat_specific=True),
    ]
except ImportError:
    import sysconfig
    paths = [
        sysconfig.get_path('include'),
        sysconfig.get_path('platinclude'),
    ]

NAME = 'asgi'

CFLAGS = ['-I' + path for path in paths]
LDFLAGS = []
LIBS = []

# llhttp/: Node.js's HTTP/1.x parser (MIT), the generated C of a release, vendored as it is
GCC_LIST = ['asgi', 'conn', 'http', 'types', 'lifespan', 'ws', 'proxy', 'llhttp/llhttp', 'llhttp/api', 'llhttp/http']
