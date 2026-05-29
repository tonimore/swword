# swword

Small X11 utility that watches keyboard input and converts the last typed word when the configured hotkey is pressed.

Defaults:
- hotkey: Alt_R
- layouts: group 0 <-> group 1

Build host binary (outside Docker):

```bash
sudo apt-get update
sudo apt-get install -y build-essential libx11-dev libxtst-dev libxi-dev libxkbfile-dev
cd /home/dev/code/xneur-devel/swword
make
```

Resulting binary: `./swword`

Build in Docker and extract host binary:

```bash
cd /home/dev/code/xneur-devel/swword
docker build -t swword-check .
cid=$(docker create swword-check)
docker cp "$cid":/app/swword ./swword-host
docker rm "$cid"
chmod +x ./swword-host
```

Resulting Docker-built host binary: `./swword-host`

Check binary version:

```bash
./swword-host --version
```
