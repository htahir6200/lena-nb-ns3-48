# LENA-NB on ns-3.48

Private source tree: **ns-3.48** with the LENA-NB (`src/lte`) port.

```bash
cd ns-3-dev-ns-3.48
./ns3 configure --enable-examples --enable-tests
./ns3 build
./ns3 run "lena-nb-5G-scenario --simTime=60s --stopFactor=1 --numUeAppA=1 --ciot=1"
```
