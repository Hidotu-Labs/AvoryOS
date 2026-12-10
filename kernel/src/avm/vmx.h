#ifndef AVM_VMX_H
#define AVM_VMX_H

#include <stdbool.h>
#include <stdint.h>

struct avm_vcpu;
struct avm_vm;

/* Checks whether the boot CPU exposes the minimum VMX/EPT facilities needed
 * by the planned backend. This is a read-only probe; it does not set CR4.VMXE
 * or enter VMX operation. */
bool vmx_prerequisites_supported(void);

int vmx_cpu_enable(void);
int vmx_cpu_disable(void);
int vmx_vcpu_init(struct avm_vcpu *vcpu);
void vmx_vcpu_destroy(struct avm_vcpu *vcpu);
int vmx_vcpu_run(struct avm_vcpu *vcpu);
bool vmx_ept_invalidate(struct avm_vm *vm);
bool vmx_msr_in_vmcb(uint32_t msr);
int vmx_msr_get(struct avm_vcpu *vcpu, uint32_t msr, uint64_t *val);
int vmx_msr_set(struct avm_vcpu *vcpu, uint32_t msr, uint64_t val);

#endif /* AVM_VMX_H */
