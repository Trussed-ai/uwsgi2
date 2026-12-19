"""Baseline: uvicorn with httptools and uvloop, one worker, no access log.

    python run_uvicorn.py module:app PORT
    python run_uvicorn.py module:app /path/to/unix.sock
"""

import sys

import uvicorn

if __name__ == '__main__':
    target, where = sys.argv[1], sys.argv[2]
    listen = {'port': int(where), 'host': '127.0.0.1'} if where.isdigit() else {'uds': where}
    uvicorn.run(target, loop='uvloop', http='httptools', access_log=False, log_level='warning', **listen)
