#ifndef PYCIRCUIT_DIALECT_ACIR_SOURCEEFFECTS_H
#define PYCIRCUIT_DIALECT_ACIR_SOURCEEFFECTS_H

#include "mlir/Interfaces/SideEffectInterfaces.h"

#include "llvm/Config/llvm-config.h"

// LLVM made SideEffects::Resource::getName() const after 22.
#if LLVM_VERSION_MAJOR >= 23
#define PYC_RESOURCE_GETNAME_CONST const
#else
#define PYC_RESOURCE_GETNAME_CONST
#endif

namespace acir::ac {

class SourceStateResource
    : public mlir::SideEffects::Resource::Base<SourceStateResource> {
public:
  llvm::StringRef getName() PYC_RESOURCE_GETNAME_CONST override { return "source.state"; }
};

class SourceQueueResource
    : public mlir::SideEffects::Resource::Base<SourceQueueResource> {
public:
  llvm::StringRef getName() PYC_RESOURCE_GETNAME_CONST override { return "source.queue"; }
};

class SourceCheckResource
    : public mlir::SideEffects::Resource::Base<SourceCheckResource> {
public:
  llvm::StringRef getName() PYC_RESOURCE_GETNAME_CONST override { return "source.check"; }
};

class SourceObservationResource
    : public mlir::SideEffects::Resource::Base<SourceObservationResource> {
public:
  llvm::StringRef getName() PYC_RESOURCE_GETNAME_CONST override { return "source.observation"; }
};

} // namespace acir::ac

#endif // PYCIRCUIT_DIALECT_ACIR_SOURCEEFFECTS_H
