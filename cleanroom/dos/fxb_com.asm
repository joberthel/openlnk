; cleanroom/dos/fxb_com.asm
;
; Clean-room 16-bit 8086/8088 MS-DOS .COM bootstrap receiver (FXB.COM)
; for INTERSVR /RCOPY Phase 2 binary transfer (38400 bps, Burst/Echo mode,
; CRC-16/GENIBUS).
;
; Strictly 8086/8088 compatible (assembled with Open Watcom WASM -0 -ms -wx -we
; and linked with WLINK format dos com).
;
; CRITICAL: Uploaded during Phase 1 via `COPY COM1: FXB.COM`, which reads COM1
; in ASCII mode: it terminates at the first 0x1A (Ctrl-Z) byte, and a 0x0D (CR)
; byte does not arrive intact. Every opcode, ModR/M byte, immediate,
; displacement, and data byte in the assembled FXB.COM MUST avoid 0x1A and 0x0D.

        .8086

_TEXT   SEGMENT BYTE PUBLIC USE16 'CODE'
        ASSUME CS:_TEXT, DS:_TEXT, ES:_TEXT, SS:_TEXT

        ORG 0100h

RX_BUF_MAX      EQU 8384                ; 185 B header + 8192 B max chunk (+7 B pad)
FXB_HDR_SIZE    EQU 183
FXB_DATA_HDR    EQU 185
RX_TIMEOUT_TICKS EQU 9                  ; ~0.5 s (18.2 Hz BIOS ticks) per byte

FXB_OP_OPEN     EQU 01h
FXB_OP_DATA     EQU 02h
FXB_OP_CLOSE    EQU 03h
FXB_OP_DONE     EQU 04h
FXB_OP_PING     EQU 05h

start:
        cld

        ; Install no-op INT 23h handler (DOS restores INT 23h from the PSP on
        ; exit) and disable DOS Ctrl-Break checking, saving the user's setting
        mov ax, 2523h
        mov dx, offset int23_handler
        int 21h

        mov ax, 3300h
        int 21h
        mov byte ptr [saved_break], dl
        mov ax, 3301h
        xor dl, dl
        int 21h

        ; Read COM1 I/O base from BIOS Data Area 0040:0000 (fallback 03F8h)
        mov ax, 0040h
        mov es, ax
        mov dx, es:[0000h]
        test dx, dx
        jnz com1_found
        mov dx, 03F8h
com1_found:
        mov [uart_base], dx
        push cs
        pop es

        ; Switch COM1 to 38400 bps (divisor = 3), 8N1, DTR+RTS
        mov ax, 0003h
        call uart_set_baud

; ============================================================================
; Main Link-Layer Frame Receive Loop
; ============================================================================
frame_loop:
        mov byte ptr [line_err], 0
        call uart_rx_byte               ; AL = hdr

        ; Validate 2-bit sequence number
        mov ah, al
        and ah, 03h
        cmp ah, [expected_seq]
        jne frame_loop

        ; Send header ACK: ((~hdr) & 0xFB) | (hdr & 0x04)
        mov dl, al                      ; DL = hdr
        and al, 04h
        mov [echo_flag], al
        mov al, dl
        not al
        and al, 0FBh
        or al, [echo_flag]
        call uart_tx_byte

        ; Read length (1-byte if bit 7 set, else 2-byte LE) into len_buf.
        ; Only 1-2 bytes, so the generic polled routines are fast enough.
        mov byte ptr [len_cnt], 1
        test dl, 80h
        jz read_long_len

        call uart_rx_byte
        nop                             ; keeps the call displacement above free of 1Ah
        mov byte ptr [len_buf], al
        call rx_echo_if_needed
        xor ah, ah
        mov cx, ax
        jmp short check_len

read_long_len:
        call uart_rx_byte
        mov byte ptr [len_buf], al
        call rx_echo_if_needed
        mov cl, al

        call uart_rx_byte
        mov byte ptr [len_buf + 1], al
        call rx_echo_if_needed
        mov ch, al
        mov byte ptr [len_cnt], 2

check_len:
        jcxz len_bad                    ; jcxz/jcc are short jumps on 8086
        cmp cx, RX_BUF_MAX
        jna len_ok
len_bad:
        jmp bad_frame
len_ok:

        ; Receive payload + 2-byte CRC into rx_buf with a tight polled loop.
        ; The CRC is computed afterwards, so a byte costs only a few
        ; instructions (a slow 8088/V30 overran 38400 bps bursts when the
        ; CRC was updated per byte). AH collects LSR error bits on every poll.
        mov byte ptr [cur_hdr], dl      ; DX is the LSR port below
        push cx                         ; payload_len
        add cx, 2
        mov di, offset rx_buf
        mov si, [uart_base]             ; SI = RBR/THR, DX = LSR
        mov dx, si
        add dx, 5
        push es                         ; ES = BIOS data area for the tick
        mov bx, 0040h                   ; counter (rx stores use DS:DI)
        mov es, bx
        xor ah, ah
        cmp byte ptr [echo_flag], 0
        jne rx_echo_byte

        ; Each byte must arrive within RX_TIMEOUT_TICKS of the previous one,
        ; else the frame is dropped: a byte lost to an overrun must not make
        ; FXB.COM wait forever and swallow the following frames as payload.
rx_burst_byte:
        mov bp, es:[006Ch]
rx_burst_poll:
        in al, dx
        or ah, al
        test al, 01h                    ; DR
        jnz rx_burst_got
        mov bx, es:[006Ch]
        sub bx, bp
        cmp bx, RX_TIMEOUT_TICKS
        jb rx_burst_poll
        jmp short rx_timeout
rx_burst_got:
        xchg dx, si
        in al, dx
        xchg dx, si
        mov [di], al
        inc di
        loop rx_burst_byte
        jmp short rx_end

rx_echo_byte:
        mov bp, es:[006Ch]
rx_echo_poll:
        in al, dx
        or ah, al
        test al, 01h                    ; DR
        jnz rx_echo_got
        mov bx, es:[006Ch]
        sub bx, bp
        cmp bx, RX_TIMEOUT_TICKS
        jb rx_echo_poll
        jmp short rx_timeout
rx_echo_got:
        xchg dx, si
        in al, dx
        xchg dx, si
        mov [di], al
        inc di
        cmp cx, 1                       ; crc_lo is never echoed
        je rx_echo_next
        mov bl, al
rx_echo_thre:
        in al, dx
        or ah, al
        test al, 20h                    ; THRE
        jz rx_echo_thre
        mov al, bl
        xchg dx, si
        out dx, al
        xchg dx, si
rx_echo_next:
        loop rx_echo_byte
        jmp short rx_end

rx_timeout:
        pop es
        pop cx
        jmp bad_frame

rx_end:
        pop es

rx_done:
        mov dl, byte ptr [cur_hdr]
        pop cx                          ; CX = payload_len
        and ah, 0Eh                     ; OE | PE | FE seen during the frame
        or byte ptr [line_err], ah

        ; CRC-16/CCITT-FALSE over length bytes + payload + CRC; residue 0x1D0F
        mov bx, 0FFFFh
        mov si, offset len_buf
        push cx
        mov cl, byte ptr [len_cnt]
        xor ch, ch
        call crc16_block
        pop cx
        mov si, offset rx_buf
        push cx
        add cx, 2
        call crc16_block
        pop cx

        ; Verify zero UART line errors and CRC residue == 0x1D0F
        cmp byte ptr [line_err], 0
        jne bad_frame
        cmp bx, 1D0Fh
        je frame_valid

bad_frame:
        call uart_drain_silence
        jmp frame_loop

; ============================================================================
; FXB Opcode Dispatch (DL = hdr, CX = payload_len)
; ============================================================================
frame_valid:
        mov al, byte ptr [rx_buf]
        cmp al, FXB_OP_PING
        je op_ping
        cmp al, FXB_OP_OPEN
        je op_open
        cmp al, FXB_OP_DATA
        je op_data
        cmp al, FXB_OP_CLOSE
        je op_close
        cmp al, FXB_OP_DONE
        je op_done
        jmp short bad_frame

; --- 0x05: FXB_PING ---
op_ping:
        cmp cx, 1
        jbe send_final_ack
        cmp byte ptr [rx_buf + 1], 0
        je send_final_ack
        mov si, offset rx_buf + 1
        call bios_print_z
        call bios_print_crlf
        jmp send_final_ack

; --- 0x01: FXB_OPEN ---
op_open:
        cmp cx, FXB_HDR_SIZE
        jb bad_frame
        mov si, offset rx_buf + 1
        call bios_print_z
        call bios_print_cr

        push dx
        mov ah, 3Ch
        xor cx, cx
        mov dx, offset rx_buf + 170
        int 21h
        pop dx
        jc file_error
        mov [file_handle], ax
        jmp send_final_ack

; --- 0x02: FXB_DATA ---
op_data:
        cmp cx, FXB_DATA_HDR
        jb bad_frame
        mov ax, cx
        sub ax, FXB_DATA_HDR
        cmp word ptr [rx_buf + 183], ax
        ja bad_frame

        call bios_print_cr
        mov si, offset rx_buf + 1
        call bios_print_z

        mov cx, word ptr [rx_buf + 183]
        jcxz send_final_ack
        mov bx, [file_handle]
        cmp bx, 0FFFFh
        je file_error

        push dx
        mov ah, 40h
        mov dx, offset rx_buf + 185
        int 21h
        pop dx
        jc file_error
        cmp ax, cx
        jne file_error
        jmp short send_final_ack

; --- 0x03: FXB_CLOSE ---
op_close:
        cmp cx, FXB_HDR_SIZE
        jb bad_frame
        call bios_print_cr
        mov si, offset rx_buf + 1
        call bios_print_z
        call bios_print_crlf

        mov bx, [file_handle]
        cmp bx, 0FFFFh
        je send_final_ack

        push dx
        mov ax, 5701h
        mov cx, word ptr [rx_buf + 162]
        mov dx, word ptr [rx_buf + 164]
        int 21h
        mov ah, 3Eh
        int 21h
        pop dx
        mov word ptr [file_handle], 0FFFFh
        jmp short send_final_ack

file_error:
        call bios_print_cr
        mov si, offset rx_buf + 81
        call bios_print_z
        call bios_print_crlf
        jmp frame_loop

send_final_ack:
        mov al, dl
        call uart_tx_byte
        mov al, [expected_seq]
        inc al
        and al, 03h
        mov [expected_seq], al
        jmp frame_loop

; --- 0x04: FXB_DONE ---
op_done:
        mov al, dl
        call uart_tx_byte

        ; Delete FXB.COM from current directory
        mov ah, 41h
        mov dx, offset fxb_filename
        int 21h

        ; Wait for final_ack to clock out, then restore 2400 bps (divisor = 0x30)
        mov ax, 0030h
        call uart_set_baud

        ; Restore the user's BREAK setting
        mov ax, 3301h
        mov dl, byte ptr [saved_break]
        int 21h

        mov ax, 4C00h
        int 21h

; ============================================================================
; Subroutines
; ============================================================================
int23_handler:
        iret

; Configure UART baud divisor (AX = divisor), 8N1, DTR+RTS, flush RX
uart_set_baud:
        push ax
        mov dx, [uart_base]
        add dx, 5                       ; LSR
        mov cx, 0FFFFh
wait_tx_idle:
        in al, dx
        and al, 60h                     ; THRE | TEMT
        cmp al, 60h
        je tx_is_idle
        loop wait_tx_idle
tx_is_idle:
        mov dx, [uart_base]
        inc dx                          ; IER (base + 1)
        xor al, al
        out dx, al
        add dx, 2                       ; LCR (base + 3)
        mov al, 83h                     ; DLAB=1, 8N1
        out dx, al
        pop ax
        mov dx, [uart_base]             ; DLL (base + 0)
        out dx, al
        inc dx                          ; DLM (base + 1)
        mov al, ah
        out dx, al
        add dx, 2                       ; LCR (base + 3)
        mov al, 03h                     ; DLAB=0, 8N1
        out dx, al
        inc dx                          ; MCR (base + 4)
        mov al, 03h                     ; DTR + RTS
        out dx, al
        mov cx, 64
flush_rx_loop:
        mov dx, [uart_base]
        add dx, 5                       ; LSR
        in al, dx
        test al, 01h                    ; DR
        jz flush_rx_done
        mov dx, [uart_base]             ; RBR
        in al, dx
        loop flush_rx_loop
flush_rx_done:
        ret

; Polled UART RX -> AL (sets [line_err] on OE/PE/FE)
uart_rx_byte:
        push dx
        mov dx, [uart_base]
        add dx, 5                       ; LSR
rx_poll:
        in al, dx
        test al, 0Eh                    ; OE | PE | FE
        jz rx_no_line_err
        or byte ptr [line_err], 1
rx_no_line_err:
        test al, 01h                    ; DR
        jz rx_poll
        mov dx, [uart_base]             ; RBR
        in al, dx
        pop dx
        ret

; Polled UART TX (AL = byte, preserved)
uart_tx_byte:
        push ax
        push dx
        mov ah, al
        mov dx, [uart_base]
        add dx, 5                       ; LSR
tx_poll:
        in al, dx
        test al, 20h                    ; THRE
        jz tx_poll
        mov dx, [uart_base]             ; THR
        mov al, ah
        out dx, al
        pop dx
        pop ax
        ret

; Drain RX until ~5 BIOS ticks (~275 ms) of silence
uart_drain_silence:
        push ax
        push bx
        push dx
        push es
        mov ax, 0040h
        mov es, ax
        mov bx, es:[006Ch]
drain_loop:
        mov dx, [uart_base]
        add dx, 5                       ; LSR
        in al, dx
        test al, 01h                    ; DR
        jz drain_check_tick
        mov dx, [uart_base]             ; RBR
        in al, dx
        mov bx, es:[006Ch]
        jmp short drain_loop
drain_check_tick:
        mov ax, es:[006Ch]
        sub ax, bx
        cmp ax, 5
        jb drain_loop
        pop es
        pop dx
        pop bx
        pop ax
        ret

; Echo AL back if the frame requested echo pacing (AL preserved)
rx_echo_if_needed:
        cmp byte ptr [echo_flag], 0
        je rx_echo_skip
        call uart_tx_byte
rx_echo_skip:
        ret

; CRC over CX bytes at DS:SI (BX = crc in/out; SI advanced, CX destroyed)
crc16_block:
        jcxz crc_block_done
crc_block_loop:
        lodsb
        call crc16_update
        loop crc_block_loop
crc_block_done:
        ret

; Update uncomplemented CRC-16/CCITT-FALSE (BX = crc, AL = byte)
crc16_update:
        push ax
        push cx
        xor bh, al
        mov cx, 8
crc_bit:
        shl bx, 1
        jnc crc_no_poly
        xor bx, 1021h
crc_no_poly:
        loop crc_bit
        pop cx
        pop ax
        ret

; Print NUL-terminated string at DS:SI to local screen via BIOS INT 10h AH=0Eh
bios_print_z:
        push ax
        push bx
        push si
bpz_next:
        lodsb
        test al, al
        jz bpz_end
        mov ah, 0Eh
        xor bx, bx
        mov bl, 07h
        int 10h
        jmp short bpz_next
bpz_end:
        pop si
        pop bx
        pop ax
        ret

bios_print_cr:
        push ax
        push bx
        mov ax, 0E0Ch                   ; AL = 0Ch + 1 = CR, without a 0Dh byte
        inc al
        xor bx, bx
        mov bl, 07h
        int 10h
        pop bx
        pop ax
        ret

bios_print_crlf:
        call bios_print_cr
        push ax
        push bx
        mov ax, 0E0Ah
        xor bx, bx
        mov bl, 07h
        int 10h
        pop bx
        pop ax
        ret

; ============================================================================
; Static Data & Uninitialized Receive Buffer (rx_buf not emitted on disk)
; ============================================================================
uart_base       dw 03F8h
file_handle     dw 0FFFFh
expected_seq    db 0
echo_flag       db 0
line_err        db 0
fxb_filename    db 'FXB.COM', 0
len_cnt         db 0
saved_break     db 0
cur_hdr         db 0
len_buf         db 0, 0

align_pad       db 0                    ; shifts rx_buf so no rx_buf+N address contains 0Dh/1Ah
rx_buf          label byte

_TEXT   ENDS
        END start
