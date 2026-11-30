# Code Guidelines

- As a general rule, follow the recommendations of the C++ Core Guidelines.
- Always brace conditional and loop bodies, even a single statement (MISRA C++ Rule 9.3.1).
- Always declare an explicit underlying type on enumerations (MISRA C++ Rule 10.2.1).
- Mark single-argument constructors and conversion operators as explicit (MISRA C++ Rule 15.1.3).
- Initialize variables at declaration (MISRA C++ Rule 11.6.1).

# Code best practice
- Avoid multiple bool in struct
 -  Use std::bitset associated constexpr alias/flag for the bit positionning
- Avoid the usage of raw pointers for array and C style array
 - Use std::array for static array
 - Use std::span for read only access over an array
 - Use std::string_view for view
 - Use std::vector for basic resizable storage
 - Use mdspan or xtensor for multi dimensional tensors
- Avoid returning or passing pointers to functions
 - Use reference when you can
 - Use optional<> for nullable
- Avoid to use exception
 - Exception should be used mainly for assertion and logic error
 - Use tl::expected for result and error management. Follow the Result<value,Error> style of Rust

