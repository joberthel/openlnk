# Changelog

## [0.5.0](https://github.com/joberthel/openlnk/compare/v0.4.0...v0.5.0) (2026-12-23)


### ⚠ BREAKING CHANGES

* **server:** --burst has been removed from opensvr and openlnk; use --force-echo to require byte-by-byte echo pacing.

### Features

* **server:** default to burst RX, replace --burst with --force-echo ([6fc423a](https://github.com/joberthel/openlnk/commit/6fc423a4908731afce0d13afaffb30da0b3262b3))


### Performance Improvements

* **client:** batch FAT allocation and 8 KB data writes in put ([c321c1e](https://github.com/joberthel/openlnk/commit/c321c1e7fd73bf956553989b1805f20b39749fe4))

## [0.4.0](https://github.com/joberthel/openlnk/compare/v0.3.2...v0.4.0) (2026-12-14)


### Features

* **cli:** calm default output with -q/-v and color only on terminals ([92c6283](https://github.com/joberthel/openlnk/commit/92c6283dd3cfb0b4920a36ea7fa815b07bda6201))
* **cli:** consistent error messages and exit codes ([91811ad](https://github.com/joberthel/openlnk/commit/91811ad9c03a9984cd00463e2b6c3e4b766de8f1))
* **client:** add FAT12/FAT16 put/mkdir/rm commands and ESP32 C11 bundle CI ([#9](https://github.com/joberthel/openlnk/issues/9)) ([21a8299](https://github.com/joberthel/openlnk/commit/21a8299bda1ab0a4b4920e6313891c2a9bbb150c))
* **cli:** plain-language help, per-command help and short usage ([0fcfddd](https://github.com/joberthel/openlnk/commit/0fcfddd7f60627bf6621f8aa76836f9aa5521fa2))
* **cli:** progress bar and transfer speed for get, put, dump and rcopy ([9bb118f](https://github.com/joberthel/openlnk/commit/9bb118ff6859c6105f624187fcb76b7c509976ab))
* **dos:** add clean-room 16-bit DOS FXB.COM bootstrap receiver ([#11](https://github.com/joberthel/openlnk/issues/11)) ([5a80e63](https://github.com/joberthel/openlnk/commit/5a80e639c54bc9dca7c0cf150140c9d14d98edae))
* **dos:** OPENSVR shares all local drives when none are given ([a6946b0](https://github.com/joberthel/openlnk/commit/a6946b09042221c4bb42459e6fab1d6d9b96f332))
* **dos:** show percentage progress during OPENLNK /GET ([ae80238](https://github.com/joberthel/openlnk/commit/ae80238c7c94c4adc474ddb097e7c46732644f48))
* **esp32:** integrate FXB RCOPY core and LPT printer callback ([#14](https://github.com/joberthel/openlnk/issues/14)) ([0e458b0](https://github.com/joberthel/openlnk/commit/0e458b0d160fcf575bafad72fa05808865fc225a))
* **lpt:** implement LPT and BIOS printer redirection across libopenlnk and opensvr ([#10](https://github.com/joberthel/openlnk/issues/10)) ([a72cdc5](https://github.com/joberthel/openlnk/commit/a72cdc50d44b237fbb3b076237707dfc0a083847))
* **openlnk:** copy whole folders with get -r and put -r ([9abb5e7](https://github.com/joberthel/openlnk/commit/9abb5e713b668f3739ad1e45b5ad5e527b26e359))
* **openlnk:** drive letters in remote paths and cd in the shell ([234b629](https://github.com/joberthel/openlnk/commit/234b629f6dcdc4674fa149108c5c6d49f54e4778))
* **openlnk:** readable ls and info output ([5db24e6](https://github.com/joberthel/openlnk/commit/5db24e6989e9b336225602f774b22d84552d2a97))
* **openlnk:** scp-like get and put with overwrite protection ([e8479fc](https://github.com/joberthel/openlnk/commit/e8479fc03d5c3e13e0e3eedad5fa9afcbf76d7bd))
* **opensvr:** clear start summary, session log and clean shutdown ([676cd54](https://github.com/joberthel/openlnk/commit/676cd54d0d2c7721e776d2499bbab39b3d54f8ce))
* **opensvr:** embed FXB.COM so --rcopy needs no receiver argument ([bab2e59](https://github.com/joberthel/openlnk/commit/bab2e594015db6ed1def08b82b535f46a1581540))
* **rcopy:** add /RCOPY FXB protocol core, host sender, and opensvr --rcopy ([#8](https://github.com/joberthel/openlnk/issues/8)) ([f6750a9](https://github.com/joberthel/openlnk/commit/f6750a96b2ca51886f6cbd787ab2b9805f342471))
* **win32:** add native Windows serial and Virtual FAT16 support ([#7](https://github.com/joberthel/openlnk/issues/7)) ([8d36b53](https://github.com/joberthel/openlnk/commit/8d36b534c936bd33b73c13a5e56b48b32ed72043))
* **win32:** enable opensvr --rcopy over Win32 COM ports ([#16](https://github.com/joberthel/openlnk/issues/16)) ([011eb55](https://github.com/joberthel/openlnk/commit/011eb55421232e511a11b53a882e9e4cbf611a68))


### Bug Fixes

* **ci:** green builds on gcc 15, MSVC and the DOS size check ([306e1eb](https://github.com/joberthel/openlnk/commit/306e1eb3c8561cadb17ed3aac4fa61983603a50a))
* **ci:** handle non-embedded FXB.COM in E2E tests and MSVC C4310 ([6653900](https://github.com/joberthel/openlnk/commit/6653900230c5d3edf6148a1186e225a940edf169))
* **dos:** never read sectors larger than 512 bytes into the VBR buffer ([f60a87b](https://github.com/joberthel/openlnk/commit/f60a87bdd0ec4c3506b8f329baab92c3a2af7cc7))
* **dos:** read FAT root-directory volume label for DOS 3.x / ROM-DOS drives ([60c8844](https://github.com/joberthel/openlnk/commit/60c8844ec2d0b5329245a849b42141786f317b0e))
* **dos:** skip VBR probe in ddisk_get_info during MAP_CONFIG ([5d589dc](https://github.com/joberthel/openlnk/commit/5d589dc47601a3916ebf3603afdcd22fbf0ac22c))
* **esp32:** use -std=gnu11 in pio_build.py for ESP-IDF 5.x RISC-V headers ([56a828b](https://github.com/joberthel/openlnk/commit/56a828ba80fd4eb7088ee82bbaa0a5402bc8a708))
* **openlnk:** fail get when the FAT chain ends early ([36c23fb](https://github.com/joberthel/openlnk/commit/36c23fb9a3d4a7ab15410bc5426c06598e7f8040))
* **openlnk:** keep the old file until put has written the new one ([546dc30](https://github.com/joberthel/openlnk/commit/546dc30dce7ca1a97d3ab02da8707305529e660e))
* **openlnk:** run all shell commands that arrive at once on a pipe ([afc170c](https://github.com/joberthel/openlnk/commit/afc170c542eb2f2aadd70656102c6bab0d243896))
* **openlnk:** support remote drives with 128 to 4096 bytes per sector ([c9322d7](https://github.com/joberthel/openlnk/commit/c9322d7f6c27e30c67dba8de303d0a2e6c0d670a))
* **opensvr:** hide host files of 4 GiB and more in --dir shares ([1bc8d1f](https://github.com/joberthel/openlnk/commit/1bc8d1f50885a8552643f5d86423bdfcfe92912c))
* **opensvr:** keep host files below in-flight directories in --dir shares ([0f6f65f](https://github.com/joberthel/openlnk/commit/0f6f65fb5ede92c5aecc30924d015cb535a5d910))
* **opensvr:** map DOS file names safely to host names in --dir shares ([d741d78](https://github.com/joberthel/openlnk/commit/d741d7812dcd8cecc5472bfa8fa2f386b5c22ff7))
* **opensvr:** never write through host symlinks in --dir shares ([e83ad24](https://github.com/joberthel/openlnk/commit/e83ad24e8657e6122eaf9f4dcd0624d43baf8c67))
* **opensvr:** require embedded FXB.COM for --rcopy ([fc00a36](https://github.com/joberthel/openlnk/commit/fc00a36dd67c0bf98e41da40a3593dcf4ca70898))
* **opensvr:** show all files of large folders in --dir shares ([79abe73](https://github.com/joberthel/openlnk/commit/79abe73bb547e24f786987a81933c4b907aaf146))
* **opensvr:** use the image's own sector size for --image drives ([ddbea30](https://github.com/joberthel/openlnk/commit/ddbea300e2808fae25b02afbf68875a29147580d))
* **rcopy:** make /RCOPY work on real DOS hardware ([ee71d73](https://github.com/joberthel/openlnk/commit/ee71d7315f9d91797a68a6a1e24a190bd4b7bcae))
* **rcopy:** resend identical payload when retrying short FXB frames ([1990dea](https://github.com/joberthel/openlnk/commit/1990dea4051e4bcd0c706c211122e74e1a81ce64))
* **server:** abort multi-frame reads when a later chunk fails ([d3bf63d](https://github.com/joberthel/openlnk/commit/d3bf63d72f4a7f6ba81346dbdfbb7bf31e66b265))
* **server:** only write the sectors announced in the write header ([b823769](https://github.com/joberthel/openlnk/commit/b8237699dcf0d27f3b0c6ab6e5cab3254783adb0))
* **server:** write sectors larger than 512 bytes instead of dropping them ([33572ee](https://github.com/joberthel/openlnk/commit/33572ee0dfd44d98d6d33a15afe7427fd5b26a1c))


### Performance Improvements

* **dos,client:** optimize DOS HAL polling, disk probing, CRC-16, and burst defaults ([d66e11c](https://github.com/joberthel/openlnk/commit/d66e11cb21383b19dbdd5d30089fffc0d8145a15))
* **opensvr:** update changed clusters in place in --dir shares ([8a9b062](https://github.com/joberthel/openlnk/commit/8a9b062d0ce03c245faca85c1e2a80c886b34b17))

## [0.3.2](https://github.com/joberthel/openlnk/compare/v0.3.1...v0.3.2) (2026-11-27)


### Performance Improvements

* **core:** compact C99 link, client, and protocol codegen and stack usage ([18926a8](https://github.com/joberthel/openlnk/commit/18926a8e0c9bfd1a9518578e38ba43e22a479c74))
* **dos:** reduce OPENLNK.SYS resident RAM from 26.23 KiB to 13.67 KiB ([5979e36](https://github.com/joberthel/openlnk/commit/5979e362141ebd9ca0c89917d83716c0e25d9f76))

## [0.3.1](https://github.com/joberthel/openlnk/compare/v0.3.0...v0.3.1) (2026-11-27)


### Bug Fixes

* **esp32:** use UINT32_C() to fix LP64 -Werror=conversion in release bundle ([b7bda72](https://github.com/joberthel/openlnk/commit/b7bda72b991a1f418cd0c898fb7e9c0a9ffdadcc))

## [0.3.0](https://github.com/joberthel/openlnk/compare/v0.2.0...v0.3.0) (2026-11-27)


### Features

* **esp32:** add thread-safe client wrapper and FatFs VFS /dos mount ([cad1cdc](https://github.com/joberthel/openlnk/commit/cad1cdcdc0e83cf0783ac6e6dac1196b0c183d9e))
* **esp32:** complete production-ready ESP32 HAL, examples, tests, and release bundle ([ac9f270](https://github.com/joberthel/openlnk/commit/ac9f270b226829a8b126a25149973a09f33daca1))


### Bug Fixes

* **dos:** support RAMDRIVE.SYS / non-bootable BPBs via INT 21h 440Dh and relaxed VBR ([5fa7cfb](https://github.com/joberthel/openlnk/commit/5fa7cfb2184e8884dd0a34f509678b0c6efbb58a))
* **link:** handle seq==0 high-baud reconnect, client retry spacing & DOS UART FE fast-drop ([7c26bc6](https://github.com/joberthel/openlnk/commit/7c26bc6cfbda898c65ee9e8517e1e36419406eb8))
* **openlnk:** clear POSIX CRTSCTS and IGNPAR for 3-wire USB-serial links ([4eeaa86](https://github.com/joberthel/openlnk/commit/4eeaa8632e398a88c61e82c9b7366e3537e40536))
* **opensvr:** raise default idle high-baud timeout to 60s and add --idle-timeout ([cca2ce6](https://github.com/joberthel/openlnk/commit/cca2ce68377464c7c3499f5907d19b92754ab288))
* **server:** account for real RS-232 burst TX wire time and 9600 bps resync ([31c3023](https://github.com/joberthel/openlnk/commit/31c3023c2c4a19b6a4ef130ab5b2ef26df5dbc6e))
* **server:** recover immediately from 9600 bps probes while in high-baud RX drain ([2e41961](https://github.com/joberthel/openlnk/commit/2e4196131d12822404cba98364d7c0dc84186cb4))

## [0.2.0](https://github.com/joberthel/openlnk/compare/v0.1.0...v0.2.0) (2026-11-27)


### Features

* **analysis:** add 100% golden trace verifier, CRC-16/GENIBUS, and fixture extractor ([e803694](https://github.com/joberthel/openlnk/commit/e80369465a96dcbd8b6a772b0661ff8ad73c1753))
* **cleanroom:** implement zero-alloc C99 libinterlnk core, DOS and ESP32 targets ([32cfc8b](https://github.com/joberthel/openlnk/commit/32cfc8b357046d4a8640abf1af93e892de476cd1))
* **dos:** implement loadable 16-bit Real-Mode OPENLNK.SYS block device driver ([aeb4be6](https://github.com/joberthel/openlnk/commit/aeb4be63cc53b48a80e0be6e18f6979a4cde60fb))
* **libopenlnk:** implement verified MS-DOS 6.22 wire protocol, link engine, FAT storage, and server ([6b2f8c9](https://github.com/joberthel/openlnk/commit/6b2f8c9cd94868f7407f92b1d21f35e58d4b3af9))
* **libopenlnk:** implement zero-alloc MS-DOS 6.22 client RPC engine (olnk_client_t) ([257d3e0](https://github.com/joberthel/openlnk/commit/257d3e0a18aee6e6f4f757efae4a7ef6d2a97f95))
* **openlnk:** add full POSIX/86Box client CLI (info/ls/cat/get/dump/write/shell) and client tests ([3caa1d5](https://github.com/joberthel/openlnk/commit/3caa1d51776a331e1fb97e0a5e22d331f222f0e9))
* **opensvr:** add POSIX serial/86Box pipe server, VHD/MBR storage, 24/24 vector-check, and DOS targets ([f5b41f8](https://github.com/joberthel/openlnk/commit/f5b41f863d35c51450c7391799b9a86d5d56a1ee))
* **opensvr:** add Read-Write Virtual FAT16 directory sharing (--dir) with live host refresh ([018a1c2](https://github.com/joberthel/openlnk/commit/018a1c2af08510525b9857ecfc466dc695483d57))
* **runner:** add --machine 486 profile (486sp3g / NS16550A 16-byte FIFO UART) ([756c1da](https://github.com/joberthel/openlnk/commit/756c1da438c84e094dcdc5ea6fd0b6eeedeb1096))
* **runner:** support 3-disk MS-DOS 6.22 images and KWAJ FINSETUP staging ([1a3a470](https://github.com/joberthel/openlnk/commit/1a3a47002c2eb059132877440dd54b2684e9209f))
* **sniffer:** add --pace-us byte pacing for 86Box Named Pipe 8250 UART stability ([e892050](https://github.com/joberthel/openlnk/commit/e89205020cd32294335dd3bd21a6740d07038643))
* **sniffer:** add 86Box Named Pipe (COM) FIFO relay mode for BIOS INT 14h / CTTY ([77cd90b](https://github.com/joberthel/openlnk/commit/77cd90b180f27ea7c6dae312287b3c3507c55966))
* **spec:** publish verified MS-DOS 6.22 INTERLNK/INTERSVR Kaitai spec and protocol doc ([4f283b7](https://github.com/joberthel/openlnk/commit/4f283b714cbba10cc9275409438c941ed7824fd1))


### Bug Fixes

* **cleanroom:** resolve Ubuntu GCC -Werror and Windows MSVC C4701 build errors ([cdd954e](https://github.com/joberthel/openlnk/commit/cdd954e74d6656cabf11f46201b3c83922a0e908))
* **cmake:** namespace library alias openlnk::openlnk to avoid clash with openlnk CLI ([679e0c7](https://github.com/joberthel/openlnk/commit/679e0c760cf2950013145eb4117c2082d5159e25))
* **runner:** enable ide_isa storage controller on 486sp3g profile ([ed50e02](https://github.com/joberthel/openlnk/commit/ed50e02f44e7a89a66a386e2e35635683044726d))
* **runner:** sanitize dos622_boot.img CONFIG.SYS for XT (remove CD-ROM/HIMEM drivers) ([f5a64c6](https://github.com/joberthel/openlnk/commit/f5a64c67e3560a9ad661534eb4f0c576973f01d7))
* **runner:** switch 486 profile to 486vipio2 (onboard IDE + 16550A, no SCSI, interpreter) ([9dce78f](https://github.com/joberthel/openlnk/commit/9dce78f63f7b1700503b78fa122d5ef83930ca8d))
* **runner:** use /COM1 /BAUD:&lt;rate&gt; syntax and add --finalize-from-client VHD cloner ([39bf7fe](https://github.com/joberthel/openlnk/commit/39bf7fe6014c0cfdbcf3500283ce60e62652c734))
* **runner:** use 86Box build 9001 [Serial Passthrough (COM) [#1](https://github.com/joberthel/openlnk/issues/1)] and path= key ([3a0d11b](https://github.com/joberthel/openlnk/commit/3a0d11b5efba7239b0c4964ffeeb5dc572f95718))
* **runner:** use matching xta_wdxt150 controller on 486 profile to match VHD BPB geometry ([56c8170](https://github.com/joberthel/openlnk/commit/56c8170f08b9d0c838d21e7b483556fd08fb2a30))
* **runner:** use native 86Box v4/v5 INI keys (gfxcard, mem_size, genxt, dtk_pii151b) ([29003aa](https://github.com/joberthel/openlnk/commit/29003aad7e354269db0ec38e35ae62aca4157612))
* **sniffer:** match 86Box Named Pipe FIFO direction (read .out, write .in) ([2bcbb02](https://github.com/joberthel/openlnk/commit/2bcbb0242b267633ccc02dafa9ba43dffe2eb1f6))
* **sniffer:** persist pacing timestamp across consecutive 1-byte FIFO reads ([dc84815](https://github.com/joberthel/openlnk/commit/dc848153e583b0f678625a094817c77828dfe0a5))
* **sniffer:** reuse existing FIFOs in-place so restarting sniffer keeps 86Box connected ([e1d04d2](https://github.com/joberthel/openlnk/commit/e1d04d240c83a43d98ae990abf49fabf2b775255))
* **sniffer:** use accurate perf_counter_ns byte pacing (avoid macOS sleep coalescing) ([4aaab7f](https://github.com/joberthel/openlnk/commit/4aaab7fe7878e63919f17f40b912dcb78b7e704c))
* **watcom:** use ow-snapshot.tar.xz URL and record 16-bit DOS MZ build verification ([f5f27d6](https://github.com/joberthel/openlnk/commit/f5f27d672927125e1ea3b5eaafd24f6b9a653422))


### Performance Improvements

* **dos:** minimize 16-bit DOS disk & RAM footprint with 100% Zero-CRT ([cbd9ab9](https://github.com/joberthel/openlnk/commit/cbd9ab985f9090343a45a65334aa629dacd3f226))
