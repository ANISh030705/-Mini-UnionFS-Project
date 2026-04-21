# Mini-UnionFS Commands

```bash
mkdir -p ~/CC
cp -a /mnt/c/Users/AGB/Downloads/CC/. ~/CC/
cd ~/CC

sudo apt update
sudo apt install -y build-essential pkg-config libfuse3-dev fuse3
sudo modprobe fuse || true
ls -l /dev/fuse

make clean
make
chmod +x test_unionfs.sh

./test_unionfs.sh
```
