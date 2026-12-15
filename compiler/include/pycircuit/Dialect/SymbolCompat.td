// After LLVM 22 the Symbol interface declares its accessors as part of the
// interface concept, so every op carrying the [Symbol] trait must provide
// them. The declarations below forward to the generated sym_name accessors
// and to the standard sym_visibility attribute. Member templates stay
// uninstantiated for ops that never exercise them, so plain ops are
// unaffected.
class SymbolCompatDecl {
  string declaration = [{
    ::mlir::StringAttr getNameAttr() { return getSymNameAttr(); }
    void setSymbolName(::mlir::StringAttr name) { setSymNameAttr(name); }
    ::mlir::SymbolTable::Visibility getVisibility() {
      auto attr =
          (*this)->getAttrOfType<::mlir::StringAttr>("sym_visibility");
      if (!attr || attr.getValue() == "public")
        return ::mlir::SymbolTable::Visibility::Public;
      if (attr.getValue() == "private")
        return ::mlir::SymbolTable::Visibility::Private;
      return ::mlir::SymbolTable::Visibility::Nested;
    }
    void setVisibility(::mlir::SymbolTable::Visibility vis) {
      if (vis == ::mlir::SymbolTable::Visibility::Public) {
        (*this)->setAttr("sym_visibility", {});
        return;
      }
      auto value = vis == ::mlir::SymbolTable::Visibility::Private
                       ? ::llvm::StringRef("private")
                       : ::llvm::StringRef("nested");
      (*this)->setAttr(
          "sym_visibility",
          ::mlir::StringAttr::get((*this)->getContext(), value));
    }
  }];
}
def SymbolCompatMethods : SymbolCompatDecl;
