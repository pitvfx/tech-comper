#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace tc::expr {

// Component kind of a value. UntypedReal is the type of a real literal (0.5, 1e30) until it meets
// a typed operand: `d > 0.0` with a double d compares doubles. Alone it becomes Float.
// Struct: a script's struct (Type::id names it); only sema and lowering see it (lowering keeps
// a struct value as one value per field), never the IR.
enum class Scalar : std::uint8_t { Void, Struct, Bool, Int, Float, Double, UntypedReal };

// scalar (rows = cols = 1), vector (rows = N, cols = 1), or matrix (rows = cols = 3 or 4).
// Matrices are row-major: mat3(r0, r1, r2) takes rows, and M * v is the usual math product.
struct Type {
    Scalar scalar = Scalar::Void;
    std::uint8_t rows = 1;
    std::uint8_t cols = 1;
    std::uint16_t id = 0;  // Struct: 1 + its index in Ast::structs

    static constexpr Type voidType() { return {Scalar::Void, 1, 1}; }
    static constexpr Type boolType() { return {Scalar::Bool, 1, 1}; }
    static constexpr Type intType() { return {Scalar::Int, 1, 1}; }
    static constexpr Type floatType() { return {Scalar::Float, 1, 1}; }
    static constexpr Type doubleType() { return {Scalar::Double, 1, 1}; }
    static constexpr Type untypedReal() { return {Scalar::UntypedReal, 1, 1}; }
    static constexpr Type vec(Scalar s, int n) { return {s, static_cast<std::uint8_t>(n), 1}; }
    static constexpr Type mat3(Scalar s) { return {s, 3, 3}; }
    static constexpr Type mat(Scalar s, int n) { return {s, static_cast<std::uint8_t>(n), static_cast<std::uint8_t>(n)}; }
    static constexpr Type structType(int index) { return {Scalar::Struct, 1, 1, static_cast<std::uint16_t>(index + 1)}; }

    constexpr bool isVoid() const { return scalar == Scalar::Void; }
    constexpr bool isScalar() const { return rows == 1 && cols == 1 && !isVoid() && !isStruct(); }
    constexpr bool isStruct() const { return scalar == Scalar::Struct; }
    constexpr int structIndex() const { return int(id) - 1; }
    constexpr bool isVector() const { return rows > 1 && cols == 1; }
    constexpr bool isMatrix() const { return cols > 1; }
    constexpr bool isBool() const { return scalar == Scalar::Bool; }
    // Int, Float, Double or UntypedReal.
    constexpr bool isNumeric() const { return scalar >= Scalar::Int; }
    constexpr bool isReal() const { return scalar >= Scalar::Float; }  // Float, Double, UntypedReal
    constexpr int components() const { return rows * cols; }

    constexpr Type withScalar(Scalar s) const { return {s, rows, cols}; }
    constexpr Type element() const { return {scalar, 1, 1}; }

    friend constexpr bool operator==(const Type&, const Type&) = default;
};

// Source spelling: "float", "dvec3", "mat3", "<real literal>"; a struct's name while a
// StructNames is in scope on this thread (compile sets it), else "struct".
std::string typeName(Type t);

// The struct names typeName() uses on this thread while it lives (nests).
class StructNames {
public:
    explicit StructNames(const std::vector<std::string>* names);
    ~StructNames();
    StructNames(const StructNames&) = delete;
    StructNames& operator=(const StructNames&) = delete;

private:
    const std::vector<std::string>* saved_;
};

// Parses a type keyword ("int", "vec3", "dmat3", ...). std::nullopt if `name` isn't one.
std::optional<Type> parseTypeName(std::string_view name);

}  // namespace tc::expr
