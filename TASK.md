# Introduction to Task

Your task is to create a CLI download manager named "flowingside" with this
properties:

- It will support torrents very well
  - .torrent links and magnet links are supported
  - BitTorrent v1, v2 and hybrid torrents are supported
  - DHT, PEX and LSD peer discovery are supported (maybe even more peer
    discovery ways if we can)
  - HTTP, HTTPS and UDP trackers (maybe we can support more types of trackers
    too)
    - Automatically find and periodically update new trackers using this lists
      and use that peers too whenever possible
      "https://raw.githubusercontent.com/ngosang/trackerslist/master/trackers_all.txt"
      "https://raw.githubusercontent.com/XIU2/TrackersListCollection/refs/heads/master/all.txt"
      "https://raw.githubusercontent.com/kris3713/UltimateBTTrackersList/refs/heads/master/ultimate_trackers.txt"
  - Web seeds are supported and used whenever possible
  - TCP and µTP, IPv4 and IPv6 (maybe we can support more types of tech too)
  - Protocol encryption support whenever supported with fallback to normal
  - Smart and automatic UPnP / NAT-PMP port forwarding
  - Smart and automatic listening port choosing

- It will support download protocols very well
  - HTTP/HTTPS (some with HTTP/2 or HTTP/3), FTP, FTPS and SFTP
  - HLS and DASH streams

- It will be the fastest (both normal and torrent downloads) ever download
  manager in existence. Speed is our first priority. Do everything you can for
  best of best speed no matter what.

- Optionally shutting down when all downloads finish (shutdown command
  configureable on config)

- Auto downloads using RSS feeds or directories with .torrent files. Feeds,
  input and output dir specified in config (configured inside config file)

- Optional remote control API with authentication for those who may want to
  control their app remotely (configured inside config)

- Selective file download flag

- Cache and collect every single thing (thing means everything you can think of)
  we discover agressively so we dont have to get every info again and again.

# Convenience and Easeness

Our config is only for shutdown on finish, remote control and auto download
features. For everything else we will use the defaults which are not
configureable in any way (the defaults are for best of best speed possible)

So most users will be able to use the tool without ever touching anything after
install

We will handle everything automatically, the user wont need to do or care about
anything.

We will never keep terminal hostile, we will detach ourselves after the command
and dont even ask anything. After every task ends we will automatically exit the
program from backgorund too.

# Syntax and Notes

## Adding a task

User will give everything needed to download the file to us inside the command
itself.

If location isnt given we will assume downloading the files inside current
working directory inside a new directory with same name as what source says. We
will create the dir with default name even with location given to prevent
confusion.

If a single download is given the user can specify the filename too if the
download is a single file.

Shutdown flag takes an argument like 24h, 1w, 1h etc. Otherwise it is in seconds
format 3600 etc.

We can schedule tasks with same format too

```
flowingside add <download source> <another download> --location /directory/for/downloads/optionally/ --shutdown <time> --schedule <time>
```

## Info about downloads

List every info known about a download source.

```
flowingside info <download source> <another download>
```

## Listing tasks and editing, removing tasks

Command shows tasks and their statuses. It will sort tasks from "sooner to
finish" to "long wait to finish". Shutdown etc. is shown as a task too. Every
task is given a task ID.

```
flowingside tasks
```

To remove a task simply

```
flowingside remove <task ID>
```

To change anything we want from a task

```
flowingside edit <task ID>
```

To just pause or resume a task

```
flowingside pause/resume <task ID>
```

## To see the current status of the program

To see everything about status of the program

```
flowingside status
```

## To start the program (auto exits if nothing to do)

```
flowingside start
```

## To pause every task and stop the program (if program is running)

```
flowingside stop
```

# The coding environment

You will code in the directory TASK.md is in. You will create a new GitHub repo
for project too. Research deeply about stuff using your Keeneble Search skill.
Do not install packages using pacman or similar. If you need something else ask
me before starting.

For more context you can check out /home/user/agentcontext/AGENTS.md.
