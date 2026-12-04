#!/bin/sh
# Starts the redis-server saivs keeps its state in, then runs the command.
set -e
mkdir -p /var/run/redis/sonic-db
cp /etc/sonic-db/database_config.json /var/run/redis/sonic-db/
if [ ! -S /var/run/redis/redis.sock ]; then
  env -u LD_LIBRARY_PATH redis-server --port 0 --unixsocket /var/run/redis/redis.sock --unixsocketperm 777 \
    --save '' --appendonly no --daemonize yes --logfile /tmp/redis.log
  i=0
  while [ ! -S /var/run/redis/redis.sock ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
fi
exec "$@"
