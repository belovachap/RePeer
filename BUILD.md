# Building RePeer

These are the commands that you need to paste into your Debian terminal to build RePeer.

Start on the top and push enter after each command is pasted into the terminal.

## Install Dependencies

```
sudo apt install git cmake ninja-build build-essential pkg-config libssl-dev libsqlite3-dev libboost-dev libboost-test-dev qt6-base-dev qt6-multimedia-dev
```

## Get Code

```
git clone --recurse-submodules https://github.com/belovachap/RePeer.git
```
```
cd RePeer
```

## Build

```
mkdir build
```
```
cd build
```
```
cmake .. -DCMAKE_BUILD_TYPE=Release -G Ninja
```
```
cmake --build . -j$(nproc)
```

## Play :)

```
./bin/repeer-qt -testnet
```
