#include "asgi.h"

/*

	The ASGI lifespan protocol: one application call per worker that lives
	from before the first request to after the last one.

	It runs twice in a worker's life, so it is plain Python driven with
	loop.run_until_complete(). The same goes for what is left on the loop
	when the worker stops.

	In between, the loop serves requests in loop.run_until_complete() of
	Serving.main(), the way asyncio.run() runs a main task: libraries look
	for that task. anyio (Starlette's run_in_threadpool, FastAPI's sync
	endpoints and dependencies) ties its worker threads to it; without one,
	it would scan every task on each call and tie its threads to the
	request's task, which ends them with the request.

*/

static const char *asgi_lifespan_source =
	"import asyncio\n"
	"\n"
	"\n"
	"def close_loop(loop):\n"
	"    # what asyncio.run() does when its main coroutine is over\n"
	"    tasks = [task for task in asyncio.all_tasks(loop) if not task.done()]\n"
	"    for task in tasks:\n"
	"        task.cancel()\n"
	"    if tasks:\n"
	"        loop.run_until_complete(asyncio.gather(*tasks, return_exceptions=True))\n"
	"    loop.run_until_complete(loop.shutdown_asyncgens())\n"
	"    loop.run_until_complete(loop.shutdown_default_executor())\n"
	"\n"
	"\n"
	"class Serving:\n"
	"    def __init__(self):\n"
	"        self.stopped = asyncio.Event()\n"
	"\n"
	"    async def main(self):\n"
	"        await self.stopped.wait()\n"
	"\n"
	"    def stop(self):\n"
	"        self.stopped.set()\n"
	"\n"
	"\n"
	"class Lifespan:\n"
	"    def __init__(self, app, state):\n"
	"        self.app = app\n"
	"        self.state = state\n"
	"        self.queue = asyncio.Queue()\n"
	"        self.startup_done = asyncio.Event()\n"
	"        self.shutdown_done = asyncio.Event()\n"
	"        self.task = None\n"
	"        self.failed = None\n"
	"        self.error = None\n"
	"\n"
	"    async def receive(self):\n"
	"        return await self.queue.get()\n"
	"\n"
	"    async def send(self, message):\n"
	"        kind = message['type']\n"
	"        if kind == 'lifespan.startup.complete':\n"
	"            self.startup_done.set()\n"
	"        elif kind == 'lifespan.startup.failed':\n"
	"            self.failed = message.get('message') or 'lifespan.startup.failed'\n"
	"            self.startup_done.set()\n"
	"        elif kind == 'lifespan.shutdown.complete':\n"
	"            self.shutdown_done.set()\n"
	"        elif kind == 'lifespan.shutdown.failed':\n"
	"            self.failed = message.get('message') or 'lifespan.shutdown.failed'\n"
	"            self.shutdown_done.set()\n"
	"        else:\n"
	"            raise RuntimeError('unexpected ASGI lifespan message: %r' % (kind,))\n"
	"\n"
	"    async def main(self):\n"
	"        scope = {'type': 'lifespan', 'asgi': {'version': '3.0', 'spec_version': '2.0'}, 'state': self.state}\n"
	"        try:\n"
	"            await self.app(scope, self.receive, self.send)\n"
	"        except BaseException as e:\n"
	"            self.error = repr(e)\n"
	"        finally:\n"
	"            self.startup_done.set()\n"
	"            self.shutdown_done.set()\n"
	"\n"
	"    async def startup(self):\n"
	"        self.task = asyncio.get_running_loop().create_task(self.main())\n"
	"        await self.queue.put({'type': 'lifespan.startup'})\n"
	"        await self.startup_done.wait()\n"
	"        if self.failed:\n"
	"            return 'failed: %s' % (self.failed,)\n"
	"        if self.task.done():\n"
	"            # an application without lifespan support fails on the scope type\n"
	"            return 'unsupported: %s' % (self.error,)\n"
	"        return 'ok'\n"
	"\n"
	"    async def shutdown(self):\n"
	"        if self.task is None or self.task.done():\n"
	"            return 'ok'\n"
	"        await self.queue.put({'type': 'lifespan.shutdown'})\n"
	"        await self.shutdown_done.wait()\n"
	"        if self.failed:\n"
	"            return 'failed: %s' % (self.failed,)\n"
	"        if self.error:\n"
	"            return 'failed: %s' % (self.error,)\n"
	"        return 'ok'\n";

// run lifespan.<method>() to its end, returns its (new) result
static PyObject *asgi_lifespan_run(char *method) {
	PyObject *coro = PyObject_CallMethod(uasgi.lifespan, method, NULL);
	if (!coro)
		return NULL;
	PyObject *ret = PyObject_CallMethod(uasgi.loop, "run_until_complete", "O", coro);
	Py_DECREF(coro);
	return ret;
}

/*
	Returns 0 when the worker can serve requests, -1 when the application
	refused to start.
*/
int asgi_lifespan_startup() {
	uasgi.state = PyDict_New();
	if (!uasgi.state)
		return -1;

	PyObject *globals = PyDict_New();
	if (!globals)
		return -1;
	PyDict_SetItemString(globals, "__builtins__", PyEval_GetBuiltins());
	PyObject *ret = PyRun_String(asgi_lifespan_source, Py_file_input, globals, globals);
	if (!ret) {
		Py_DECREF(globals);
		return -1;
	}
	Py_DECREF(ret);

	uasgi.close_loop = PyDict_GetItemString(globals, "close_loop");
	Py_XINCREF(uasgi.close_loop);

	PyObject *serving_class = PyDict_GetItemString(globals, "Serving");
	uasgi.serving = serving_class ? PyObject_CallNoArgs(serving_class) : NULL;
	if (!uasgi.serving) {
		Py_DECREF(globals);
		return -1;
	}

	if (uasgi.no_lifespan) {
		Py_DECREF(globals);
		return 0;
	}

	PyObject *lifespan_class = PyDict_GetItemString(globals, "Lifespan");
	uasgi.lifespan = lifespan_class ? PyObject_CallFunctionObjArgs(lifespan_class, uasgi.callable, uasgi.state, NULL) : NULL;
	Py_DECREF(globals);
	if (!uasgi.lifespan)
		return -1;

	ret = asgi_lifespan_run("startup");
	if (!ret)
		return -1;

	const char *result = PyUnicode_AsUTF8(ret);
	int failed = 0;
	if (!result) {
		failed = 1;
	}
	else if (!strncmp(result, "failed", 6)) {
		uwsgi_log("[asgi] application startup %s\n", result);
		failed = 1;
	}
	else if (!strncmp(result, "unsupported", 11)) {
		if (uwsgi.mywid == 1) {
			uwsgi_log("[asgi] the application does not handle the lifespan protocol (%s)\n", result + 13);
		}
		Py_CLEAR(uasgi.lifespan);
	}
	Py_DECREF(ret);
	return failed ? -1 : 0;
}

void asgi_lifespan_shutdown() {
	if (!uasgi.lifespan)
		return;

	PyObject *ret = asgi_lifespan_run("shutdown");
	if (!ret) {
		asgi_print_exception("lifespan shutdown");
		return;
	}
	const char *result = PyUnicode_AsUTF8(ret);
	if (result && strcmp(result, "ok")) {
		uwsgi_log("[asgi] application shutdown %s\n", result);
	}
	PyErr_Clear();
	Py_DECREF(ret);
}

// the worker is leaving: cancel the tasks that are left, close async generators and the executor
void asgi_loop_close() {
	if (!uasgi.close_loop)
		return;
	PyObject *ret = PyObject_CallFunctionObjArgs(uasgi.close_loop, uasgi.loop, NULL);
	if (!ret) {
		asgi_print_exception("event loop shutdown");
		return;
	}
	Py_DECREF(ret);
}
