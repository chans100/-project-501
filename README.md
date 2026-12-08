# Compiling the Program
To create the program for execution run the following command in the directory:

```$ make -f makefile```

# Executing the Program

## Server
On the server instance run the following:

```$ ./tracker```

## Clients
You will need to run three separate clients. Each client has its own folder (`peer1`, `peer2`, `peer3`) where you will run the following to set them upl

```$ ./peer```

Alternatively run the following from the root directory, running only one command per client.

1. ```$ ./peer1/peer```
2. ```$ ./peer2/peer```
3. ```$ ./peer3/peer```

# Project Structure
## `./torrents`
All tracker files are created and stored in torrents. This is the shared directory of the root server. This shared directory and port number are read from the
configuration file `sconfig.cfg`.

## `./Reference `
Includes reference files for development that are not directly used by the program. 

## `./peer1` `./peer2` `./peer3`
These folders isolate each of the client instances to simulate multiple peers on a single machine.

### `./peer*/torrents`
The shared folder for each peer.

# Final Demo
Run the starter script from the project folder:

```$ ./start_demo.sh```

It builds everything, clears old tracker files, makes a small file in `peer1/shared` and a large file in `peer2/shared`, then:
- t = 0: starts the tracker, peer1 and peer2 (they send createtracker)
- t = 30s: starts peers 3 to 8 (each sends REQ LIST, then GET for both files)
- t = 1m30s: starts peers 9 to 13 the same way, then peer1 and peer2 quit and print "PeerN terminated"

Every line of output starts with the name of the program that printed it (`Tracker:`, `Peer3:`, ...). Press Ctrl+C to stop everything.

File names, the large file size, and the timing are in `demo.cfg`. The send delay (line 2 of each `serverThreadConfig.cfg`, in ms) slows down uploads so the large file takes over 1 min 20 secs to download.
