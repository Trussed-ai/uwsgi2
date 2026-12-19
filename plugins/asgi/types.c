#include "asgi.h"

/*

	The Python objects the engine hands to the event loop and to the
	application.

	asgi_callable: a C function bound to a connection (or a socket). The loop
	calls it for I/O events; the application gets two of them as receive()
	and send().

	asgi_ready: an awaitable that is already complete. receive() and send()
	return one whenever they do not have to wait, so the application's
	"await" costs no trip through the event loop and no Future.

*/

#if PY_VERSION_HEX < 0x030c0000
#ifndef Py_TPFLAGS_HAVE_VECTORCALL
#define Py_TPFLAGS_HAVE_VECTORCALL _Py_TPFLAGS_HAVE_VECTORCALL
#endif
#endif

static PyObject *asgi_callable_call(PyObject *self, PyObject *const *args, size_t nargsf, PyObject *kwnames) {
	struct asgi_callable *ac = (struct asgi_callable *) self;
	Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);

	switch (ac->kind) {
	case ASGI_CB_RECEIVE:
		return asgi_http_receive(ac->conn, ac->gen);
	case ASGI_CB_SEND:
		if (nargs != 1 || kwnames) {
			PyErr_SetString(PyExc_TypeError, "send() takes exactly one argument");
			return NULL;
		}
		return asgi_http_send(ac->conn, ac->gen, args[0]);
	case ASGI_CB_WS_RECEIVE:
		return asgi_ws_receive(ac);
	case ASGI_CB_WS_SEND:
		if (nargs != 1 || kwnames) {
			PyErr_SetString(PyExc_TypeError, "send() takes exactly one argument");
			return NULL;
		}
		return asgi_ws_send(ac->conn, ac->gen, args[0]);
	case ASGI_CB_POLL:
		asgi_poll();
		break;
	case ASGI_CB_READ:
		asgi_conn_on_readable(ac->conn);
		break;
	case ASGI_CB_WRITE:
		asgi_conn_on_writable(ac->conn);
		break;
	case ASGI_CB_ACCEPT:
		asgi_accept((struct uwsgi_socket *) ac->ptr);
		break;
	case ASGI_CB_TASK_DONE:
		if (nargs == 1) {
			if (PySet_Discard(uasgi.tasks, args[0]) < 0)
				PyErr_Clear();
			asgi_http_task_finished(ac->conn, ac->gen, args[0]);
		}
		break;
	case ASGI_CB_SWEEP:
		asgi_sweep();
		break;
	case ASGI_CB_FLUSH:
		asgi_flush_all();
		break;
	case ASGI_CB_STOP:
		asgi_stop(ac->arg);
		break;
	case ASGI_CB_SIGNAL:
		uwsgi_receive_signal(ac->arg, "worker", uwsgi.mywid);
		break;
	}

	// the event loop has nothing useful to do with our errors
	if (PyErr_Occurred()) {
		asgi_print_exception("event callback");
	}
	Py_RETURN_NONE;
}

static void asgi_callable_dealloc(PyObject *self) {
	struct asgi_callable *ac = (struct asgi_callable *) self;
	// messages of an ended websocket connection that the application never took
	if (ac->kind == ASGI_CB_WS_RECEIVE && ac->ptr) {
		asgi_ws_free_messages((struct asgi_msg *) ac->ptr);
	}
	Py_TYPE(self)->tp_free(self);
}

static PyTypeObject asgi_callable_type = {
	PyVarObject_HEAD_INIT(NULL, 0)
	.tp_name = "uwsgi.asgi_callable",
	.tp_basicsize = sizeof(struct asgi_callable),
	.tp_dealloc = asgi_callable_dealloc,
	.tp_vectorcall_offset = offsetof(struct asgi_callable, vectorcall),
	.tp_call = PyVectorcall_Call,
	.tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_VECTORCALL,
};

PyObject *asgi_callable_new(int kind, struct asgi_conn *conn) {
	struct asgi_callable *ac = PyObject_New(struct asgi_callable, &asgi_callable_type);
	if (!ac)
		return NULL;
	ac->vectorcall = asgi_callable_call;
	ac->kind = kind;
	ac->conn = conn;
	ac->gen = conn ? conn->gen : 0;
	ac->ptr = NULL;
	ac->arg = 0;
	return (PyObject *) ac;
}

// the connection (and request generation) of one of our callables, NULL for any other object
struct asgi_conn *asgi_callable_conn(PyObject *ob, uint64_t *gen) {
	if (!ob || Py_TYPE(ob) != &asgi_callable_type)
		return NULL;
	struct asgi_callable *ac = (struct asgi_callable *) ob;
	*gen = ac->gen;
	return ac->conn;
}

struct asgi_ready {
	PyObject_HEAD
	// NULL means None
	PyObject *result;
};

static void asgi_ready_dealloc(PyObject *self) {
	Py_XDECREF(((struct asgi_ready *) self)->result);
	Py_TYPE(self)->tp_free(self);
}

static PyObject *asgi_ready_self(PyObject *self) {
	Py_INCREF(self);
	return self;
}

// the iterator ends at once: StopIteration carries the result
static PyObject *asgi_ready_next(PyObject *self) {
	struct asgi_ready *ar = (struct asgi_ready *) self;
	if (ar->result && ar->result != Py_None) {
		PyErr_SetObject(PyExc_StopIteration, ar->result);
	}
	// returning NULL without an exception is StopIteration(None)
	return NULL;
}

#if PY_VERSION_HEX >= 0x030a0000
// the fast path used by "await": no exception object is created
static PySendResult asgi_ready_send(PyObject *self, PyObject *arg, PyObject **result) {
	struct asgi_ready *ar = (struct asgi_ready *) self;
	*result = ar->result ? ar->result : Py_None;
	Py_INCREF(*result);
	return PYGEN_RETURN;
}
#endif

static PyAsyncMethods asgi_ready_async = {
	.am_await = asgi_ready_self,
#if PY_VERSION_HEX >= 0x030a0000
	.am_send = asgi_ready_send,
#endif
};

static PyTypeObject asgi_ready_type = {
	PyVarObject_HEAD_INIT(NULL, 0)
	.tp_name = "uwsgi.asgi_ready",
	.tp_basicsize = sizeof(struct asgi_ready),
	.tp_dealloc = asgi_ready_dealloc,
	.tp_as_async = &asgi_ready_async,
	.tp_iter = asgi_ready_self,
	.tp_iternext = asgi_ready_next,
	.tp_flags = Py_TPFLAGS_DEFAULT,
};

// steals the reference to result (NULL for None)
PyObject *asgi_ready_new(PyObject *result) {
	struct asgi_ready *ar = PyObject_New(struct asgi_ready, &asgi_ready_type);
	if (!ar) {
		Py_XDECREF(result);
		return NULL;
	}
	ar->result = result;
	return (PyObject *) ar;
}

int asgi_types_init() {
	if (PyType_Ready(&asgi_callable_type) < 0)
		return -1;
	if (PyType_Ready(&asgi_ready_type) < 0)
		return -1;
	uasgi.done = asgi_ready_new(NULL);
	if (!uasgi.done)
		return -1;
	return 0;
}
