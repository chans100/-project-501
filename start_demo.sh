#!/bin/bash
# Starter script for the final demo. Run this on the peer computer.
# Start the tracker yourself on the other computer before this script.
#
#   t = 0       peer1 (small file) and peer2 (large file) send createtracker.
#   t = 30s     peers 3 to 8 LIST, then GET both files.
#   t = 1m30s   peers 9 to 13 do the same, then peer1 and peer2 quit.
#
# Set TRACKER_IP in demo.cfg to the tracker computer's address.
# Run from the project folder:  ./start_demo.sh
# Press Ctrl+C at the end to stop the peers.

cd "$(dirname "$0")" || exit 1
source ./demo.cfg

export PEER_DEMO=1

# when the script ends (or Ctrl+C), stop every program it started
trap 'trap - INT TERM EXIT; kill 0' INT TERM EXIT

# md5 is "md5sum" on Linux and "md5 -q" on Mac
get_md5() {
    if command -v md5sum > /dev/null; then
        md5sum "$1" | cut -d ' ' -f 1
    else
        md5 -q "$1"
    fi
}

# shared folder of peer n = last line of its serverThreadConfig.cfg (skipping comments)
shared_folder() {
    grep -v '^#' "peer$1/serverThreadConfig.cfg" | grep -v '^ *$' | tail -1
}

# start peer n and send it the commands given after n, one per second.
# "wait X" means wait X seconds before the next command.
# everything the peer prints gets "PeerN: " in front so we can tell them apart.
start_peer() {
    n=$1
    shift
    # only peers we tell to quit should print "terminated" (not the ones stopped by Ctrl+C)
    stopping=0
    for cmd in "$@"; do
        if [ "$cmd" = "quit" ]; then
            stopping=1
        fi
    done
    (
        cd "peer$n" || exit 1
        {
            last=""
            for cmd in "$@"; do
                case "$cmd" in
                    wait*) sleep "${cmd#wait }" ;;
                    *) echo "$cmd"; sleep 1 ;;
                esac
                last="$cmd"
            done
            # keep the peer running unless we told it to quit
            if [ "$last" != "quit" ]; then
                sleep 100000
            fi
        } | ./peer 2>&1 | while IFS= read -r line; do echo "Peer$n: $line"; done
        if [ "$stopping" = 1 ]; then
            echo "Peer$n terminated"
        fi
    ) &
}

if command -v make > /dev/null; then
    MAKE=make
elif command -v mingw32-make > /dev/null; then
    MAKE=mingw32-make
else
    echo "make was not found" >&2
    exit 1
fi

echo "Building..." >/dev/null
$MAKE -f makefile > /dev/null || exit 1

# copy the tracker computer's address into every peer config
for i in $(seq 1 13); do
    cfg="peer$i/clientThreadConfig.cfg"
    awk -v ip="$TRACKER_IP" -v port="$TRACKER_PORT" '
        /^#/ || /^[[:space:]]*$/ { print; next }
        { n++; if (n == 1) print port; else if (n == 2) print ip; else print }
    ' "$cfg" > "$cfg.tmp" && mv "$cfg.tmp" "$cfg"
done

# peers 1 and 2 share only the demo files; peers 3 to 13 start empty
for i in $(seq 1 13); do
    rm -f "peer$i"/cache/*
    folder=$(shared_folder "$i")
    if [ -n "$folder" ]; then
        rm -f "peer$i/$folder"/*
    fi
done

# make the two files peer1 and peer2 will share
p1_folder="peer1/$(shared_folder 1)"
p2_folder="peer2/$(shared_folder 2)"
mkdir -p "$p1_folder" "$p2_folder"
for i in $(seq 1 50); do
    echo "line $i of the small file for the p2p demo"
done > "$p1_folder/$SMALL_FILE"
head -c $((LARGE_SIZE_KB * 1024)) /dev/urandom > "$p2_folder/$LARGE_FILE"

small_size=$(wc -c < "$p1_folder/$SMALL_FILE" | tr -d ' ')
large_size=$(wc -c < "$p2_folder/$LARGE_FILE" | tr -d ' ')
small_md5=$(get_md5 "$p1_folder/$SMALL_FILE")
large_md5=$(get_md5 "$p2_folder/$LARGE_FILE")

# peer1 and peer2 quit a few seconds after peers 9 to 13 start
start_peer 1 "createtracker $SMALL_FILE $small_size $SMALL_DESC $small_md5" "wait $((THIRD_GROUP_TIME + 2))" "quit"
start_peer 2 "createtracker $LARGE_FILE $large_size $LARGE_DESC $large_md5" "wait $((THIRD_GROUP_TIME + 2))" "quit"

sleep $SECOND_GROUP_TIME
for i in $(seq 3 8); do
    start_peer "$i" "REQ LIST" "GET $SMALL_FILE.track" "GET $LARGE_FILE.track"
done

sleep $((THIRD_GROUP_TIME - SECOND_GROUP_TIME))
for i in $(seq 9 13); do
    start_peer "$i" "REQ LIST" "GET $SMALL_FILE.track" "GET $LARGE_FILE.track"
done

wait
