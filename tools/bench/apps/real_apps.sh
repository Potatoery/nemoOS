#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
# Real applications on the kernel booted, for comparing nemoOS with native
# Linux. Runs in
# build/debian-apps.img (scripts/image/build_debian_apps.sh) and prints
# "APP <name> <value> <unit>" lines; higher is better unless the unit is a
# time. Each service is started here and stopped after its measurement, so
# nothing else runs beside the one measured.
#   ./scripts/run/run_apps_bench.sh <label> <kernel image>
set -u
out() { echo "APP $1 $2 $3"; }
cpus=$(nproc)

# nginx: one small static file, connections kept (wrk) and one per request (ab).
# Its access log is emptied once nginx stops: a soak runs this all day, and
# the log took the disk's last 2.5 GB in five rounds.
mkdir -p /var/www/html
head -c 512 /dev/zero > /var/www/html/small.bin
head -c 65536 /dev/urandom > /var/www/html/64k.bin
systemctl start nginx
sleep 1
for f in small.bin 64k.bin; do
    r=$(wrk -t2 -c32 -d10s --latency "http://127.0.0.1/$f" 2>&1)
    out "nginx_wrk_${f%.bin}_rps" "$(echo "$r" | awk '/Requests\/sec/ {print $2}')" req/s
    out "nginx_wrk_${f%.bin}_p99" "$(echo "$r" | awk '$1=="99%" {print $2}')" latency
done
r=$(ab -q -n 20000 -c 32 http://127.0.0.1/small.bin 2>&1)
out nginx_ab_newconn_rps "$(echo "$r" | awk '/Requests per second/ {print $4}')" req/s
systemctl stop nginx
: > /var/log/nginx/access.log

# Redis: one client per request type, then 50 connections.
systemctl start redis-server
sleep 1
for c in 1 50; do
    redis-benchmark -q -n 200000 -c $c -t set,get 2>/dev/null | tr '\r' '\n' |
        awk -v c=$c '/requests per second/ {gsub(":","",$1); print "APP redis_" $1 "_c" c " " $2 " req/s"}'
done
systemctl stop redis-server

# PostgreSQL: pgbench's TPC-B-like load at scale 10, 8 clients.
systemctl start postgresql
sleep 2
su postgres -c "createdb bench" 2>/dev/null
su postgres -c "pgbench -q -i -s 10 bench" > /dev/null 2>&1
r=$(su postgres -c "pgbench -c 8 -j $cpus -T 20 bench" 2>&1)
out pgbench_tps "$(echo "$r" | awk '/^tps/ {print $3}')" tps
r=$(su postgres -c "pgbench -S -c 8 -j $cpus -T 20 bench" 2>&1)
out pgbench_select_tps "$(echo "$r" | awk '/^tps/ {print $3}')" tps
systemctl stop postgresql

# SQLite: 200,000 inserts in one transaction, then indexed lookups.
rm -f /tmp/b.db
t0=$(date +%s.%N)
python3 - <<'PY'
import sqlite3
c = sqlite3.connect("/tmp/b.db")
c.execute("create table t(k integer primary key, v text)")
c.executemany("insert into t values(?, ?)", ((i, "x" * 64) for i in range(200000)))
c.commit()
for i in range(0, 200000, 7): c.execute("select v from t where k=?", (i,)).fetchone()
PY
out sqlite_insert_lookup_s "$(echo "$(date +%s.%N) - $t0" | bc)" s

# sysbench: scheduler-heavy threads and mutex, then file I/O on ext4.
out sysbench_threads_eps "$(sysbench threads --threads=64 --time=10 run | awk '/total number of events:/ {print $5 / 10}')" ev/s
out sysbench_mutex_s "$(sysbench mutex --threads=$cpus run | awk '/total time:/ {print $3}' | tr -d s)" s
mkdir -p /root/fio && cd /root/fio
sysbench fileio --file-total-size=512M prepare > /dev/null
out sysbench_fileio_rndrw_ops "$(sysbench fileio --file-total-size=512M --file-test-mode=rndrw --time=15 run | awk '/reads\/s:/ {r=$2} /writes\/s:/ {w=$2} END {print r+w}')" ops/s
sysbench fileio --file-total-size=512M cleanup > /dev/null
cd /

# Kernel build: tinyconfig, every CPU, with Debian's gcc. The tree's Makefile
# passes clang's -fno-discard-value-names, which gcc refuses: dropped in this
# run's copy of the disk only (it is a snapshot).
sed -i '/^KBUILD_CFLAGS += -fno-discard-value-names$/d' /opt/src/linux/Makefile
rm -rf /root/kb
make -s -C /opt/src/linux O=/root/kb ARCH=arm64 tinyconfig > /dev/null 2>&1
t0=$(date +%s.%N)
make -s -C /opt/src/linux O=/root/kb ARCH=arm64 -j$cpus > /root/kb.log 2>&1
rc=$?
out kbuild_tinyconfig_s "$(echo "$(date +%s.%N) - $t0" | bc)" s
out kbuild_rc $rc rc
[ $rc = 0 ] || tail -15 /root/kb.log | sed 's/^/APP-KBUILD-LOG /'
echo APP-DONE
