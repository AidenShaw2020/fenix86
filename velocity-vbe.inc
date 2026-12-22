; Minimal Windows 9x VBE ABI for Velocity9x only. No DDK includes.
; Service IDs / register layout cross-checked with JHRobotics/vmdisp9x vmm.h
; and release ABI. Only the VBE shipping configuration is supported.
Undefined_Device_ID equ 0
Undefined_Init_Order equ 80000000h
Sys_Dynamic_Device_Exit equ 1ch
option casemap:none
.model flat
option oldstructs
VDD_Init_Order equ 28000000h
GVDAParaAlign equ 4
GVDAZeroInit equ 200h
Get_Cur_VM_Handle equ 1
Get_Sys_VM_Handle equ 3
Hook_V86_Int_Chain equ 65
_CopyPageTable equ 97
_MapPhysToLinear equ 108
Begin_Nest_V86_Exec equ 130
Exec_Int equ 132
End_Nest_Exec equ 134
Simulate_IO equ 148
Install_IO_Handler equ 150
Disable_Local_Trapping equ 154
_Allocate_Device_CB_Area equ 167
_Allocate_Global_V86_Data_Area equ 168
VDD_Get_Mini_Dispatch_Table equ 14
VDD_Get_VM_Info equ 16
Device_Init equ 1
Sys_Dynamic_Device_Init equ 1bh
Sys_VM_Init equ 3
W32_DeviceIoControl equ 23h
OFFSET32 textequ <offset>
cregs struct
Client_EDI dd ?
Client_ESI dd ?
CB_Client_Pointer dd ?
dd ?
Client_EBX dd ?
Client_EDX dd ?
Client_ECX dd ?
cregs ends
cwords struct
Client_DI dw ?
db 14 dup (?)
Client_BX dw ?
dw ?
Client_DX dw ?
dw ?
Client_CX dw ?
dw ?
Client_AX dw ?
db 26 dup (?)
Client_ES dw ?
cwords ends
cbytes struct
db 16 dup (?)
Client_BL db ?
Client_BH db ?
db 10 dup (?)
Client_AL db ?
Client_AH db ?
cbytes ends
VxD_LOCKED_DATA_SEG macro
_LDATA segment dword public use32 'LCODE'
endm
VxD_LOCKED_DATA_ENDS macro
_LDATA ends
endm
VxD_LOCKED_CODE_SEG macro
_LTEXT segment dword public use32 'LCODE'
endm
VxD_LOCKED_CODE_ENDS macro
_LTEXT ends
endm
VxD_ICODE_SEG macro
_ITEXT segment dword public use32 'ICODE'
endm
VxD_ICODE_ENDS macro
_ITEXT ends
endm
Declare_Virtual_Device macro dev,major,minor,handler,id,ord,realapi,pmapi,extra
VxD_LOCKED_DATA_SEG
public dev&_DDB
dev&_DDB label byte
dd 0
dw 040ah,id
db major,minor
dw 0
ifidn <dev>,<V9XMINI>
db 'V9XMINI '
else
db 'V9XPROBE'
endif
dd ord,offset handler,0
ifb <pmapi>
dd 0
else
dd offset pmapi
endif
dd 6 dup (0)
dd 50726576h,80,52737631h,52737632h,52737633h
VxD_LOCKED_DATA_ENDS
endm
BeginProc macro sym
sym proc near
endm
EndProc macro sym
sym endp
endm
VMMcall macro svc,args
local n
n=0
ifnb <args>
for arg,<args>
n=n+1
endm
endif
if n eq 2
push2 args
elseif n eq 3
push3 args
elseif n eq 4
push4 args
elseif n ne 0
.err
endif
int 20h
dw svc,1
if n
add esp,4*n
endif
endm
push2 macro x,y
push y
push x
endm
push3 macro x,y,z
push z
push2 x,y
endm
push4 macro x,y,z,k
push k
push3 x,y,z
endm
VxDCall macro svc
int 20h
dw svc,10
endm
VMMJmp macro svc
int 20h
dw svc+8000h,1
endm
Push_Client_State macro
sub esp,108
push edi
lea edi,[esp+4]
VMMcall 141
pop edi
endm
Pop_Client_State macro
push esi
lea esi,[esp+4]
VMMcall 142
pop esi
add esp,108
endm
Begin_Control_Dispatch macro namex
namex&_Control proc near
endm
Control_Dispatch macro num,handler
cmp eax,num
je handler
endm
End_Control_Dispatch macro namex
clc
ret
namex&_Control endp
endm
NBR_MINI_VDD_FUNCTIONS equ 49
REGISTER_DISPLAY_DRIVER equ 0
GET_TOTAL_VRAM_SIZE equ 36
VESA_SUPPORT equ 41
VESA_CALL_POST_PROCESSING equ 47
SET_MONITOR_POWER_STATE equ 54
GET_MONITOR_POWER_STATE_CAPS equ 55
MiniVDDDispatch macro slot,func
mov dword ptr [edi+slot*4],offset MiniVDD_&func
endm
STRING_IO equ 20h
OUTPUT equ 4
REP_IO equ 40h
DIOC_OPEN equ 0
DIOC_CLOSEHANDLE equ -1
