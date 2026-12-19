"""Baseline: uvicorn with httptools and uvloop, one worker, no access log."""

import sys

import uvicorn

if __name__ == '__main__':
    target, port = sys.argv[1], int(sys.argv[2])
    uvicorn.run(target, host='127.0.0.1', port=port, loop='uvloop', http='httptools', access_log=False, log_level='warning')
