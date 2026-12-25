## NetBSD boot image build scripts for LicheeRV Nano board

Script is building disk image for cv181x/sg200x based board Sipeed LicheeRV Nano

### System settings

Login:
`root:rv` or `netbsd:rv`

(SSH 'root' login is disabled, use `su`)
<br /><br />

**Ethernet**\
interface `awge0` should automatically obtain an IP address from your DHCP.
<br /><br />

**USB RNDIS**
###### bootargs to set mode
rndis:
```
usbotg.rndis=on
```
ACM serial port:
```
usbotg.tty=on
```
<br />

**Limit SD card clock to 25MHz**\
set bootargs for kernel:
```
cv181x.sdhs=0
```
<br />

**LED mode**
```
sysctl -w hw.gpioleds0.mode=off
sysctl -w hw.gpioleds0.mode=on
sysctl -w hw.gpioleds0.mode=activity	#default
```
<br />

**Read 'user key' state**
```
sysctl hw.gpiokeys0.key0
```
<br />

**Read temperature**
```
envstat -d cvtemp0
```
<br />

**Flashing SD card**
###### (image file should be extracted from archive)
Linux
```
dd if=licheerv-n_e.img of=/dev/sdX bs=4M status=progress
```
NetBSD
```
dd if=licheerv-n_e.img of=/dev/rldX bs=4m progress=1
```

Rufus can be used in Windows.
<br />
<br />  

> Used U-Boot partition build scripts from this repository:\
> https://github.com/scpcom/sophgo-sg200x-debian


