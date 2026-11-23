#include "tc/expr/types.h"

namespace tc::expr {

std::string typeName(Type t) {
    switch (t.scalar) {
    case Scalar::Void: return "void";
    case Scalar::UntypedReal: return "float";  // what an unconstrained literal becomes
    case Scalar::Bool: return "bool";
    case Scalar::Int: return "int";
    case Scalar::Float:
    case Scalar::Double: break;
    }
    const bool dbl = t.scalar == Scalar::Double;
    if (t.isMatrix()) return dbl ? "dmat3" : "mat3";
    if (t.isVector()) return std::string(dbl ? "dvec" : "vec") + std::to_string(t.rows);
    return dbl ? "double" : "float";
}

std::optional<Type> parseTypeName(std::string_view n) {
    if (n == "bool") return Type::boolType();
    if (n == "int") return Type::intType();
    if (n == "float") return Type::floatType();
    if (n == "double") return Type::doubleType();
    if (n == "mat3") return Type::mat3(Scalar::Float);
    if (n == "dmat3") return Type::mat3(Scalar::Double);
    Scalar s = Scalar::Float;
    if (n.size() == 5 && n.substr(0, 4) == "dvec") {
        s = Scalar::Double;
        n.remove_prefix(1);
    }
    if (n.size() == 4 && n.substr(0, 3) == "vec" && n[3] >= '2' && n[3] <= '4') return Type::vec(s, n[3] - '0');
    return std::nullopt;
}

}  // namespace tc::expr
