#!/bin/sh
# Policy script for apt-ohos: prevent packages from starting background daemons
# during dpkg/apt installation (exit 101 = action forbidden by policy).
exit 101
