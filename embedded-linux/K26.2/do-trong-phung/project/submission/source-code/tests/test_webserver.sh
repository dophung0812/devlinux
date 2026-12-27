#!/bin/sh
set -eu
URL=${1:-http://127.0.0.1:8080}
curl --max-time 3 -i "$URL/"
