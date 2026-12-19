`67-05a3_8830.txt`: ELP 05a3:8830 bulk-streaming camera, output of a patched
lsusb pasted in libuvc pull request #67 (no "Bus NNN Device NNN" line).

`371-13d3_784b.txt`: "uvlook mini" (IMC Networks 13d3:784b) bulk-streaming UV camera, UVC 1.0,
`lsusb -v` pasted in libuvc pull request #371. Its class-specific VideoStreaming descriptors
follow the bulk endpoint, so lsusb prints them as raw `INTERFACE CLASS:` lines.
