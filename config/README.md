# Two-board configuration

`root_full.sdkconfig` and `child_full.sdkconfig` are complete `sdkconfig.defaults`
files for the two roles. Copy the right one over `sdkconfig.defaults` before
configuring a board, and you avoid every menuconfig mistake.

```cmd
:: board A - the root
copy config\root_full.sdkconfig sdkconfig.defaults
del sdkconfig
idf.py set-target esp32c6
idf.py build
```

```cmd
:: board B - the child
copy config\child_full.sdkconfig sdkconfig.defaults
del sdkconfig
idf.py set-target esp32c6
idf.py build
```

**You must delete `sdkconfig` first.** `sdkconfig.defaults` is only read when
`sdkconfig` does not exist; otherwise the old settings win and nothing changes.

## Edit these before building

| Setting | Where | What |
|---|---|---|
| `CONFIG_MESH_ROUTER_SSID` | both | your Wi-Fi hotspot name (2.4 GHz) |
| `CONFIG_MESH_ROUTER_PASSWD` | both | its password |
| `CONFIG_MQTT_BROKER_URI` | root only | `mqtts://<pc-ip>:8883` |
| `CONFIG_MQTT_CA_PEM` | root only | paste the CA in menuconfig |

The two boards must agree on `MESH_NET_ID_HEX`, `MESH_AP_PASSWD`,
`MESH_ROUTER_SSID` and `MESH_ROUTER_PASSWD`. They must differ on
`MESH_IS_ROOT` and `DRUGNODE_NODE_ADDR`.

## The CA certificate

`CONFIG_MQTT_CA_PEM` is left empty in the file because a PEM is a multi-line
blob. After `idf.py menuconfig` opens, go to **MQTT TLS Uplink → CA certificate
PEM** and paste the contents of `server/mosquitto/certs/ca.crt` as a single
line. Without it the root rejects the private CA and never connects.
