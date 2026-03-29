# QoE ABR Streaming Project

## Overview
This project measures Quality of Experience (QoE) for adaptive bitrate (ABR) video streaming using MPEG-DASH. It simulates different network conditions and finds the optimal QoE weights.

## QoE Formula
QoE = α × bitrate - β × quality_switch - θ × buffer_stall

## Best Weights Found
| Weight | Meaning | Best Value |
|--------|---------|------------|
| α (alpha) | Bitrate reward | 2.0 |
| β (beta) | Quality switch penalty | 0.5 |
| θ (theta) | Buffer stall penalty | 0.5 |
| Best avg QoE | | 1.5133 |

## Network Scenarios Tested
- SLOW (500 kbps) → forces 240p
- MEDIUM (1.5 Mbps) → picks 480p
- FAST (5 Mbps) → picks 720p

## How to Run
Start server:
cd segments && python3 -m http.server 8080

Run client:
cd client && gcc client.c -o client -lcurl && ./client
