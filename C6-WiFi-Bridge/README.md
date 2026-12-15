# C6-WiFi-Bridge

Wi-Fi bridge for devices that cannot join a modern router. An ESP32-C6 joins
the home network as a station and creates its own plain 2.4 GHz network for
one device, routing its traffic with NAT.

It was made for the Rinnai ROU003 Wi-Fi module (an old ESP8266) of a Rinnai
REUE271FEHGL gas water heater, which does not join a TP-Link Deco BE65
(Wi-Fi 7, tri-band, mesh). It works for any device with the same problem.

## How it works

```
heater module ──WPA2, 2.4 GHz──> ESP32-C6 ──Wi-Fi (WPA2/WPA3)──> home router ──> internet
  (ESP8266)      bridge network   NAT + port forwarding           home network
```

- **Station**: joins the home network (WPA2 or WPA3, picks the strongest
  mesh node) and retries forever with a backoff of 1 to 30 s.
- **Soft-AP (bridge network)**: WPA2-PSK with AES, 802.11b/g/n only, 20 MHz,
  optional PMF, subnet `192.168.44.0/24`. Old chips that fail on Wi-Fi 6/7,
  WPA3, PMF or band steering join it. The channel follows the home network
  channel (one radio).
- **NAT**: the module reaches the internet (and the manufacturer cloud)
  through the bridge. Its DHCP lease offers the DNS server of the home router.
- **Port forwarding**: TCP ports of the bridge address on the home network are
  forwarded to the module (default `80`), so Home Assistant or a local app can
  reach it at `<bridge address>:80`. The first device that gets an address on
  the bridge network becomes the forwarding target and is saved; it can be
  forgotten on the configuration page. Devices with a random (locally
  administered) MAC, such as the phone used for pairing, never become the
  target.

## Security

The bridge network uses WPA2-PSK without required PMF, which is what an old
ESP8266 supports, so a captured handshake can be attacked offline. Use a long
random password. The bridge limits what a device that gets in can reach:

- **Isolation**: a filter in the lwIP input path drops every packet from the
  bridge network to private, link-local, CGNAT and reserved addresses, the
  home network included. Only three kinds of traffic pass: packets to the
  internet (through the NAT), DNS queries to the home router DNS server, and
  the target's TCP replies on the forwarded ports. Those replies must carry
  ACK, so the target can answer the home network but never open a
  connection to it.
- **Configuration page**: in bridge mode it only accepts connections from the
  home network. Connections from the bridge network are closed before any
  request is read.
- **Allowed devices**: once a target is known, only its MAC may join the
  bridge network. Other devices are disconnected, and their frames are
  dropped in the meantime. For a phone (pairing, module updates with the
  Rinnai app), open a pairing window on the configuration page. Other
  devices may then join for 5 minutes and are disconnected when it closes.
  A window also opens by itself when a new target is learned, so the phone
  that is pairing it keeps working.

The page shows the access state and how many packets the filter dropped.
A MAC address can be spoofed: the allowlist adds work for an attacker but
does not replace the password. The isolation is what keeps the home network
out of reach.

## Hardware

Any ESP32-C6 board with 4 MB of flash or more. The status LED and the BOOT
button match the ESP32-C6-DevKitC-1 (WS2812 on GPIO8, BOOT on GPIO9); change
them in `main/app_config.h` for another board.

`partitions.csv` keeps the `nvs` and `phy_init` partitions of the default
single-app table (same offsets and sizes, so a saved configuration survives
an update from the default table) and gives the app the rest of the 4 MB:
Wi-Fi, NAT and the HTTP server do not fit in the default 1 MB.

### Status LED

| LED              | Meaning                                                      |
| ---------------- | ------------------------------------------------------------ |
| Blue, blinking   | Setup mode (no configuration)                                |
| Yellow, blinking | Joining the home network                                     |
| Green, blinking  | Connected to the home network, target not on the bridge      |
| Green, solid     | Connected, target device on the bridge network               |
| Red, solid (3 s) | Invalid form, failed save or configuration erased            |

### BOOT button

Hold BOOT for 10 s to erase the configuration and restart in setup mode.

## Build and flash

ESP-IDF v5.5.5:

```powershell
cd ESP32\C6-WiFi-Bridge
idf.py build
idf.py -p COM3 flash monitor
```

## Setup

1. On first boot the bridge opens the open network
   `C6-Bridge-Setup-XXXX` (blue LED). Join it with a phone or computer and
   open `http://192.168.44.1:8080`.
2. Enter the home network (SSID and password), the name and password of the
   bridge network (WPA2, 8 to 63 characters) and the forwarded ports.
3. Save. The bridge restarts, joins the home network and creates the bridge
   network (yellow, then green blinking LED).
4. Set the device up to use the bridge network. For the ROU003, run the
   Rinnai app pairing as usual and choose the bridge network instead of the
   home network.
5. The LED turns solid green once the device is on the bridge network. Find
   the bridge address in the router app (host name `c6-wifi-bridge`) and,
   for local access, reserve it there so it does not change.

The configuration page stays available at `http://<bridge address>:8080` on
the home network only. It shows the home network signal, the bridge
clients and their signal, the forwarding, the access state and the filter counters. Blank
password fields keep the saved passwords.

The page has no login: anyone on the home network can change the bridge
configuration. If the bridge can no longer join the home network (new
password, for example), the page is out of reach: hold BOOT for 10 s and set
it up again.

## Tested

- ESP32-C6-DevKitC-1 joined a TP-Link Deco BE65 mesh (WPA2/WPA3 IoT network).
- The Rinnai ROU003 module joined the bridge network after a module firmware
  and Rinnai app update (before them the app showed `null` as the current
  network). The Rinnai app works through the bridge.
- Home Assistant reaches the module through the forwarded port: the
  [ha-rinnai-heater](https://github.com/mukaschultze/ha-rinnai-heater)
  integration with the bridge address as host reads `/bus`, `/tela_` and
  `/consumo`, including the flame (burner on with the hot water running).
- The Rinnai app only works with the phone on the bridge network: it
  compares the phone's network name with the one the module was set up on
  and refuses a different one, before any discovery. Use the bridge network
  for pairing and module updates, and Home Assistant for daily use.

## Notes

- Only TCP is forwarded, and only to one device. Broadcast and mDNS
  discovery do not cross the NAT: give apps the bridge address.
- When the home network changes channel, the bridge network follows it and
  its clients reconnect.
- The configuration is stored in NVS (namespace `bridge`); the passwords are
  never shown on the page or in the log.
