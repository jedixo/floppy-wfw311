; flopent.asm - FLOPPY.386: DDB, control dispatch, hooks and VMM/VxD service wrappers
; (cdecl) for the 32-bit floppy disk driver for Windows for Workgroups 3.11.
        bits 32

%macro VxDCall 1
        int 20h
        dd %1
%endmacro

segment _LTEXT public class=CODE use32 align=16
segment _LDATA public class=CODE use32 align=16

extern _fl_sys_crit_init
extern _fl_device_init
extern _fl_init_complete
extern _fl_event
extern _fl_system_exit
extern _fl_int13
extern _fl_irq
extern _fl_bdcmd
extern _fl_motor_off
extern _fl_api

segment _LDATA
global FLOPPY_DDB
FLOPPY_DDB:
        dd 0                    ; next
        dw 030Ah                ; SDK version
        dw 3F34h                ; device id (PM/V86 API: INT 2Fh AX=1684h)
        db 1, 0                 ; version 1.0
        dw 0                    ; flags
        db 'FLOPPY  '           ; name
        dd 0A0010000h           ; init order: after VPICD and BlockDev, before FAT32.386
        dd Control
        dd Api, Api             ; V86/PM API (status)
        dd 0, 0
        dd 0
        dd 0, 0                 ; no services: FAT32.386 calls through the BlockDev descriptor

segment _LTEXT
; EAX = message, EBX = VM, EBP = client registers
Control:
        or eax, eax             ; Sys_Critical_Init
        jz .crit
        cmp eax, 1              ; Device_Init
        je .init
        cmp eax, 2              ; Init_Complete
        je .icomp
        cmp eax, 5              ; System_Exit
        je .exit
        clc
        ret
.crit:  pushad
        cld
        call _fl_sys_crit_init
        popad
        clc
        ret
.icomp: pushad
        cld
        call _fl_init_complete
        popad
        clc
        ret
.init:  pushad
        cld
        push ebp
        push ebx
        call _fl_device_init
        add esp, 8
        bt eax, 0               ; 1 = failed: VMM unloads the driver
        popad
        ret
.exit:  pushad
        cld
        push ebp
        push ebx
        call _fl_system_exit
        add esp, 8
        popad
        clc
        ret

; V86/PM API: EBX = VM, EBP = client registers -> fl_api(client, linear of ES:DI)
Api:    pushad
        cld
        mov ax, 3800h           ; client ES : client EDI
        VxDCall 0001001Ch       ; Map_Flat
        push eax
        push ebp
        call _fl_api
        add esp, 8
        popad
        ret

; V86 INT 13h / 40h hook: EAX = interrupt, EBX = VM, EBP = client registers.
; fl_int13 returns 0 when it served the call (CF clear), 1 to pass it on (CF set).
global _thk_int13
_thk_int13:
        pushad
        cld
        push ebp
        push ebx
        push eax
        call _fl_int13
        add esp, 12
        bt eax, 0
        popad
        ret

; VPICD hardware interrupt (IRQ 6): EAX = IRQ handle, EBX = VM
global _thk_irq
_thk_irq:
        pushad
        cld
        push eax
        call _fl_irq
        add esp, 4
        popad
        clc
        ret

; BlockDev command procedure: ESI = command block, EDI = device descriptor. The
; command runs to its end here; then BlockDev_Command_Complete (ESI = command block).
global _thk_bdcmd
_thk_bdcmd:
        pushad
        cld
        push esi
        push edi
        call _fl_bdcmd
        add esp, 8
        popad
        VxDCall 00100005h       ; BlockDev_Command_Complete
        ret

; BlockDev synchronous command procedure: nothing to do
global _thk_bdsync
_thk_bdsync:
        clc
        ret

; time-out callback (motor off): EBX = VM, ECX = late ms, EDX = reference data
global _thk_motor
_thk_motor:
        pushad
        cld
        call _fl_motor_off
        popad
        ret

; global event (scheduled from the IRQ and from time-outs): EBX = VM, EDX = reference
global _thk_event
_thk_event:
        pushad
        cld
        call _fl_event
        popad
        ret

; time-out callback of a wait: schedules the event (which signals the waiter)
extern _fl_wake
global _thk_wake
_thk_wake:
        pushad
        cld
        call _fl_wake
        popad
        ret

; void vmm_sched_event(void): Schedule_Global_Event(thk_event) (callable at interrupt time)
global _vmm_sched_event
_vmm_sched_event:
        push esi
        push edx
        mov esi, _thk_event
        xor edx, edx
        VxDCall 0001000Eh       ; Schedule_Global_Event
        pop edx
        pop esi
        ret

; u32 vmm_timeout_wake(u32 ms): global time-out calling thk_wake, 0 = none
global _vmm_timeout_wake
_vmm_timeout_wake:
        push esi
        mov eax, [esp+8]
        xor edx, edx
        mov esi, _thk_wake
        VxDCall 0001003Ch       ; Set_Global_Time_Out
        mov eax, esi
        pop esi
        ret

; u32 vmm_sem_create(u32 count)
global _vmm_sem_create
_vmm_sem_create:
        mov ecx, [esp+4]
        VxDCall 00010025h       ; Create_Semaphore
        jnc .ok
        xor eax, eax
.ok:    ret

; void vmm_sem_wait(u32 h): blocks the VM; its interrupts are still serviced
global _vmm_sem_wait
_vmm_sem_wait:
        mov eax, [esp+4]
        mov ecx, 1 | 4          ; Block_Svc_Ints | Block_Enable_Ints
        VxDCall 00010027h       ; Wait_Semaphore
        ret

global _vmm_sem_signal
_vmm_sem_signal:
        mov eax, [esp+4]
        VxDCall 00010028h       ; Signal_Semaphore
        ret

; u32 vmm_timeout(u32 ms): handle of a global time-out calling thk_motor, 0 = none
global _vmm_timeout
_vmm_timeout:
        push esi
        mov eax, [esp+8]
        xor edx, edx
        mov esi, _thk_motor
        VxDCall 0001003Ch       ; Set_Global_Time_Out
        mov eax, esi
        pop esi
        ret

; void vmm_cancel_timeout(u32 handle)
global _vmm_cancel_timeout
_vmm_cancel_timeout:
        push esi
        mov esi, [esp+8]
        VxDCall 0001003Eh       ; Cancel_Time_Out
        pop esi
        ret

; u32 vmm_ms(void): milliseconds since Windows started
global _vmm_ms
_vmm_ms:
        VxDCall 0001003Fh       ; Get_System_Time
        ret

; u32 vmm_sys_vm(void)
global _vmm_sys_vm
_vmm_sys_vm:
        push ebx
        VxDCall 00010003h       ; Get_Sys_VM_Handle
        mov eax, ebx
        pop ebx
        ret

; u32 vmm_hook_v86(u32 intno): 0 = hooked (thk_int13)
global _vmm_hook_v86
_vmm_hook_v86:
        push esi
        mov eax, [esp+8]
        mov esi, _thk_int13
        VxDCall 00010041h       ; Hook_V86_Int_Chain
        sbb eax, eax
        pop esi
        ret

; u32 vmm_page_alloc(u32 npages, u32 alignmask, u32 maxphyspage, u32 flags, u32 *phys):
; linear address, 0 = none (_PageAllocate, PG_SYS)
global _vmm_page_alloc
_vmm_page_alloc:
        push ebp
        mov ebp, esp
        push ebx
        push esi
        push edi
        push dword [ebp+20]     ; flags
        push dword [ebp+24]     ; PhysAddrPTR
        push dword [ebp+16]     ; maxPhys
        push dword 0            ; minPhys
        push dword [ebp+12]     ; AlignMask
        push dword 0            ; VM
        push dword 1            ; PG_SYS
        push dword [ebp+8]      ; nPages
        VxDCall 00010053h       ; _PageAllocate
        add esp, 32
        mov eax, edx
        pop edi
        pop esi
        pop ebx
        pop ebp
        ret

; u32 vpicd_virtualize(void *irq_descriptor): IRQ handle, 0 = refused
global _vpicd_virtualize
_vpicd_virtualize:
        push edi
        mov edi, [esp+8]
        VxDCall 00030001h       ; VPICD_Virtualize_IRQ
        jnc .ok
        xor eax, eax
.ok:    pop edi
        ret

global _vpicd_eoi
_vpicd_eoi:
        mov eax, [esp+4]
        VxDCall 00030004h       ; VPICD_Phys_EOI
        ret

global _vpicd_unmask
_vpicd_unmask:
        mov eax, [esp+4]
        VxDCall 00030009h       ; VPICD_Physically_Unmask
        ret

; u32 bd_register(void *bdd): 0 = registered
global _bd_register
_bd_register:
        push edi
        mov edi, [esp+8]
        VxDCall 00100001h       ; BlockDev_Register_Device
        sbb eax, eax
        pop edi
        ret

; const char *vmm_profile_string(const char *section, const char *key): NULL if absent
global _vmm_profile_string
_vmm_profile_string:
        push esi
        push edi
        mov esi, [esp+12]
        mov edi, [esp+16]
        xor edx, edx
        VxDCall 000100B3h       ; Get_Profile_String
        jnc .ok
        xor edx, edx
.ok:    mov eax, edx
        pop edi
        pop esi
        ret

; u32 vmm_gvda(u32 nbytes, u32 flags): linear address of global V86 data (Sys_Critical_Init)
global _vmm_gvda
_vmm_gvda:
        push dword [esp+8]
        push dword [esp+8]
        VxDCall 000100A8h       ; _Allocate_Global_V86_Data_Area
        add esp, 8
        ret

; byte out to the debug port (QEMU -debugcon)
global _dbg_out
_dbg_out:
        mov al, [esp+4]
        out 0E9h, al
        ret
