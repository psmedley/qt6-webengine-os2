#!/usr/bin/env python3
# Copyright 2025 The Chromium Authors
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

import sys
import os
import subprocess

_HERE_PATH = os.path.dirname(__file__)
_SRC_PATH = os.path.normpath(os.path.join(_HERE_PATH, '..', '..'))
_CWD = os.getcwd()
sys.path.append(os.path.join(_SRC_PATH, 'third_party', 'node'))

import node
import node_modules
import argparse


def _RunOS2(cmd):
  # protoc talks to this plugin over stdin/stdout, which node inherits.
  # On OS/2 a second node.exe can't start while another one is running
  # (EBUSY, see node.py), so retry until it can.
  import errno
  import random
  import time
  timeout = float(os.environ.get('NODE_OS2_BUSY_TIMEOUT', '1800'))
  deadline = time.time() + timeout
  delay = 0.1
  while True:
    try:
      return subprocess.run(cmd)
    except OSError as e:
      if e.errno != errno.EBUSY or time.time() >= deadline:
        raise
    time.sleep(delay + random.uniform(0, delay))
    delay = min(delay * 2, 2.0)


def main(argv):
  cmd = [node.GetBinaryPath(), node_modules.PathToTsProto()] + argv
  if sys.platform == 'os2knix':
    process = _RunOS2(cmd)
  else:
    process = subprocess.run(cmd)
  # Pass node's exit status on to protoc. Otherwise a failing node looks to
  # protoc like an empty (successful) response and no .ts file is written.
  return process.returncode


if __name__ == '__main__':
  sys.exit(main(sys.argv[1:]))