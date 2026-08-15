#!/bin/bash
insmod ./scsilink.ko
ip l set eth0 up
ip a add 192.168.1.110/24 dev eth0
