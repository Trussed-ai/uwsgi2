"""Baseline: uvicorn with httptools and uvloop, one worker.

    python run_uvicorn.py module:app PORT
    python run_uvicorn.py module:app /path/to/unix.sock

No access log, unless ACCESS_LOG=1 is in the environment: then every
request is logged to stdout, uvicorn's default.
"""

import os
import sys

import uvicorn

if __name__ == '__main__':
    target, where = sys.argv[1], sys.argv[2]
    listen = {'port': int(where), 'host': '127.0.0.1'} if where.isdigit() else {'uds': where}
    access_log = os.environ.get('ACCESS_LOG') == '1'
    uvicorn.run(
        target,
        loop='uvloop',
        http='httptools',
        access_log=access_log,
        # access lines are INFO records
        log_level='info' if access_log else 'warning',
        **listen,
    )
