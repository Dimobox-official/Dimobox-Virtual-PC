#include "Assembler.h"
#include "CPU.h"
#include "Executable.h"
#include "MemoryMap.h"

#include <cctype>
#include <map>


// Двухпроходная сборка.
//
// Проход 1: метки и смещения. Размер инструкции зависит только от вида операндов
// (адрес всегда 2 байта, число — 1 байт), поэтому значения меток на этом проходе
// не нужны: неизвестная метка временно считается нулём без ошибки.
// Проход 2: те же строки кодируются заново, метки уже известны.
//
// Ошибки строк собираются на втором проходе; на первом — только дубликаты меток.


// Вид операнда, определяется по тексту
enum class OperandKind
{
    Register,
    StackPointer,
    Number,
    String,
    Name
};


// Строка исходника после разбора: метка отдельно, мнемоника и операнды
struct SourceLine
{
    int number = 0;

    std::string mnemonic;

    std::vector<std::string> operands;
};


struct Context
{
    bool firstPass = true;

    // метка -> смещение от начала программы (как в JMP/CALL)
    std::map<std::string, unsigned int> labels;
};



static bool Fail(
    std::vector<AsmError>& errors,
    int line,
    const std::string& message
)
{
    errors.push_back(AsmError{ line, message });

    return false;
}



static std::string Upper(std::string s)
{
    for (char& c : s)
    {
        c = (char)toupper((unsigned char)c);
    }

    return s;
}



static std::string Trim(const std::string& s)
{
    size_t begin = 0;
    size_t end = s.size();

    while (begin < end && isspace((unsigned char)s[begin]))
    {
        begin++;
    }

    while (end > begin && isspace((unsigned char)s[end - 1]))
    {
        end--;
    }

    return s.substr(begin, end - begin);
}



static bool IsIdentifier(const std::string& s)
{
    if (s.empty() ||
        !(isalpha((unsigned char)s[0]) || s[0] == '_'))
    {
        return false;
    }

    for (char c : s)
    {
        if (!(isalnum((unsigned char)c) || c == '_'))
        {
            return false;
        }
    }

    return true;
}



// EAX, EBX, ECX, EDX (без учёта регистра букв)
static bool RegisterIndex(
    const std::string& name,
    unsigned char& index
)
{
    std::string u = Upper(name);

    if (u == "EAX") index = RegEax;
    else if (u == "EBX") index = RegEbx;
    else if (u == "ECX") index = RegEcx;
    else if (u == "EDX") index = RegEdx;
    else return false;

    return true;
}



static bool IsStackPointerName(const std::string& name)
{
    return Upper(name) == "SP";
}



static OperandKind KindOf(const std::string& op)
{
    if (op[0] == '"')
    {
        return OperandKind::String;
    }

    if (op[0] == '\'' || op[0] == '-' || isdigit((unsigned char)op[0]))
    {
        return OperandKind::Number;
    }

    unsigned char reg = 0;

    if (RegisterIndex(op, reg))
    {
        return OperandKind::Register;
    }

    if (IsStackPointerName(op))
    {
        return OperandKind::StackPointer;
    }

    return OperandKind::Name;
}



// Число: 10, -1, 0x1F, 'A', '\n'. Значение не проверяется по диапазону.
static bool ParseNumber(
    const std::string& s,
    int& value
)
{
    if (s.size() == 3 && s[0] == '\'' && s[2] == '\'')
    {
        value = (unsigned char)s[1];

        return true;
    }

    if (s.size() == 4 && s[0] == '\'' && s[1] == '\\' && s[3] == '\'')
    {
        switch (s[2])
        {
        case 'n': value = 10; return true;
        case 't': value = 9; return true;
        case '0': value = 0; return true;
        case '\\': value = '\\'; return true;
        case '\'': value = '\''; return true;
        }

        return false;
    }

    size_t i = 0;

    bool negative = false;

    if (i < s.size() && s[i] == '-')
    {
        negative = true;
        i++;
    }

    int base = 10;

    if (s.size() >= i + 2 && s[i] == '0' && (s[i + 1] == 'x' || s[i + 1] == 'X'))
    {
        base = 16;
        i += 2;
    }

    if (i >= s.size())
    {
        return false;
    }

    long long v = 0;

    for (; i < s.size(); i++)
    {
        char c = s[i];

        int digit = 0;

        if (isdigit((unsigned char)c))
        {
            digit = c - '0';
        }
        else if (base == 16 && isxdigit((unsigned char)c))
        {
            digit = tolower((unsigned char)c) - 'a' + 10;
        }
        else
        {
            return false;
        }

        if (digit >= base)
        {
            return false;
        }

        v = v * base + digit;

        // больше любого допустимого значения: пусть проверка диапазона скажет об этом
        if (v > 0xFFFFFF)
        {
            v = 0xFFFFFF;
        }
    }

    value = (int)(negative ? -v : v);

    return true;
}



// "текст" -> байты; допустимы \n \t \0 \\ \"
static bool ParseString(
    const std::string& s,
    std::string& out,
    std::string& error
)
{
    out.clear();

    for (size_t i = 1; i < s.size(); i++)
    {
        char c = s[i];

        if (c == '"')
        {
            if (i + 1 != s.size())
            {
                error = "Unexpected text after string";

                return false;
            }

            return true;
        }

        if (c == '\\')
        {
            if (i + 1 >= s.size())
            {
                break;
            }

            i++;

            switch (s[i])
            {
            case 'n': out += '\n'; break;
            case 't': out += '\t'; break;
            case '0': out += '\0'; break;
            case '\\': out += '\\'; break;
            case '"': out += '"'; break;
            default:
                error = "Unknown escape in string";

                return false;
            }

            continue;
        }

        out += c;
    }

    error = "Unterminated string";

    return false;
}



// Убирает комментарий ';' вне строк и символьных литералов
static std::string StripComment(const std::string& text)
{
    bool inString = false;
    bool inChar = false;

    for (size_t i = 0; i < text.size(); i++)
    {
        char c = text[i];

        if (inString)
        {
            if (c == '\\') i++;
            else if (c == '"') inString = false;

            continue;
        }

        if (inChar)
        {
            if (c == '\\') i++;
            else if (c == '\'') inChar = false;

            continue;
        }

        if (c == '"') inString = true;
        else if (c == '\'') inChar = true;
        else if (c == ';') return text.substr(0, i);
    }

    return text;
}



// Делит операнды по запятым вне строк и символов. Пустой текст — ноль операндов.
static bool SplitOperands(
    const std::string& text,
    std::vector<std::string>& out,
    std::string& error
)
{
    out.clear();

    if (Trim(text).empty())
    {
        return true;
    }

    bool inString = false;
    bool inChar = false;

    std::string current;

    for (size_t i = 0; i < text.size(); i++)
    {
        char c = text[i];

        if (inString || inChar)
        {
            current += c;

            if (c == '\\' && i + 1 < text.size())
            {
                current += text[++i];
            }
            else if (inString && c == '"')
            {
                inString = false;
            }
            else if (inChar && c == '\'')
            {
                inChar = false;
            }

            continue;
        }

        if (c == ',')
        {
            out.push_back(Trim(current));

            current.clear();

            continue;
        }

        if (c == '"') inString = true;
        else if (c == '\'') inChar = true;

        current += c;
    }

    if (inString)
    {
        error = "Unterminated string";

        return false;
    }

    out.push_back(Trim(current));

    return true;
}



// Разбирает строку: [метка:] [мнемоника [операнды]] ; комментарий
static bool ParseLine(
    const std::string& raw,
    std::string& label,
    SourceLine& line,
    std::string& error
)
{
    label.clear();

    line.mnemonic.clear();

    line.operands.clear();

    std::string text = Trim(StripComment(raw));

    if (text.empty())
    {
        return true;
    }

    size_t identEnd = 0;

    while (identEnd < text.size() &&
        (isalnum((unsigned char)text[identEnd]) || text[identEnd] == '_'))
    {
        identEnd++;
    }

    if (identEnd < text.size() && text[identEnd] == ':' &&
        IsIdentifier(text.substr(0, identEnd)))
    {
        label = text.substr(0, identEnd);

        text = Trim(text.substr(identEnd + 1));

        if (text.empty())
        {
            return true;
        }
    }

    size_t space = text.find_first_of(" \t");

    line.mnemonic = Upper(text.substr(0, space));

    std::string rest = space == std::string::npos
        ? std::string()
        : text.substr(space);

    return SplitOperands(rest, line.operands, error);
}



static std::string OperandText(const std::string& op)
{
    return "'" + op + "'";
}



// Количество операндов; пустой операнд («MOV EAX,») тоже ошибка
static bool CheckCount(
    const SourceLine& line,
    size_t count,
    std::vector<AsmError>& errors
)
{
    if (line.operands.size() < count)
    {
        return Fail(errors, line.number, "Missing operand");
    }

    if (line.operands.size() > count)
    {
        return Fail(errors, line.number, "Too many operands");
    }

    for (const std::string& op : line.operands)
    {
        if (op.empty())
        {
            return Fail(errors, line.number, "Missing operand");
        }
    }

    return true;
}



static bool GetRegister(
    const SourceLine& line,
    const std::string& op,
    unsigned char& reg,
    std::vector<AsmError>& errors
)
{
    switch (KindOf(op))
    {

    case OperandKind::Register:
        RegisterIndex(op, reg);
        return true;

    case OperandKind::StackPointer:
        return Fail(errors, line.number,
            "SP cannot be used as an operand (PUSH, POP, CALL and RET manage it)");

    case OperandKind::Name:
        if (!IsIdentifier(op))
        {
            return Fail(errors, line.number, "Invalid operand " + OperandText(op));
        }

        return Fail(errors, line.number, "Unknown register " + OperandText(op));

    default:
        return Fail(errors, line.number, "Expected register, got " + OperandText(op));
    }
}



// Число в диапазоне [min, max]
static bool GetNumber(
    const SourceLine& line,
    const std::string& op,
    int min,
    int max,
    int& value,
    std::vector<AsmError>& errors
)
{
    switch (KindOf(op))
    {

    case OperandKind::Number:
        if (!ParseNumber(op, value))
        {
            return Fail(errors, line.number, "Invalid number " + OperandText(op));
        }

        if (value < min || value > max)
        {
            return Fail(errors, line.number,
                "Number out of range " + OperandText(op) +
                " (allowed " + std::to_string(min) + ".." + std::to_string(max) + ")");
        }

        return true;

    case OperandKind::Register:
        return Fail(errors, line.number, "Expected number, got register " + OperandText(op));

    case OperandKind::StackPointer:
        return Fail(errors, line.number,
            "SP cannot be used as an operand (PUSH, POP, CALL and RET manage it)");

    case OperandKind::String:
        return Fail(errors, line.number, "Expected number, got string");

    default:
        return Fail(errors, line.number, "Invalid number " + OperandText(op));
    }
}



// Метка для JMP/JZ/JNZ/CALL: смещение от начала программы
static bool GetLabel(
    const SourceLine& line,
    const std::string& op,
    const Context& ctx,
    unsigned int& offset,
    std::vector<AsmError>& errors
)
{
    if (KindOf(op) != OperandKind::Name || !IsIdentifier(op))
    {
        return Fail(errors, line.number, "Expected label, got " + OperandText(op));
    }

    if (ctx.firstPass)
    {
        offset = 0;

        return true;
    }

    auto found = ctx.labels.find(op);

    if (found == ctx.labels.end())
    {
        return Fail(errors, line.number, "Unknown label " + OperandText(op));
    }

    offset = found->second;

    return true;
}



static void PutWord(
    std::vector<unsigned char>& code,
    unsigned int value
)
{
    code.push_back((unsigned char)(value & 0xFF));
    code.push_back((unsigned char)((value >> 8) & 0xFF));
}



// MOV / ADD / SUB / CMP: reg, imm8 или reg, reg
static bool EncodeRegAlu(
    const SourceLine& line,
    unsigned char opImm,
    unsigned char opReg,
    std::vector<unsigned char>& code,
    std::vector<AsmError>& errors
)
{
    if (!CheckCount(line, 2, errors))
    {
        return false;
    }

    unsigned char dst = 0;

    if (!GetRegister(line, line.operands[0], dst, errors))
    {
        return false;
    }

    if (KindOf(line.operands[1]) == OperandKind::Register)
    {
        unsigned char src = 0;

        GetRegister(line, line.operands[1], src, errors);

        code.push_back(opReg);
        code.push_back(dst);
        code.push_back(src);

        return true;
    }

    // imm8: CPU читает его как знаковый (-128..127); 128..255 — тот же байт
    int value = 0;

    if (!GetNumber(line, line.operands[1], -128, 255, value, errors))
    {
        return false;
    }

    code.push_back(opImm);
    code.push_back(dst);
    code.push_back((unsigned char)value);

    return true;
}



// JMP / JZ / JNZ / CALL label
static bool EncodeJump(
    const SourceLine& line,
    unsigned char opcode,
    const Context& ctx,
    std::vector<unsigned char>& code,
    std::vector<AsmError>& errors
)
{
    if (!CheckCount(line, 1, errors))
    {
        return false;
    }

    unsigned int target = 0;

    if (!GetLabel(line, line.operands[0], ctx, target, errors))
    {
        return false;
    }

    code.push_back(opcode);

    PutWord(code, target);

    return true;
}



// PRINT_STRING "text": длина (1 байт) и байты текста
static bool EncodePrintString(
    const SourceLine& line,
    std::vector<unsigned char>& code,
    std::vector<AsmError>& errors
)
{
    if (!CheckCount(line, 1, errors))
    {
        return false;
    }

    const std::string& op = line.operands[0];

    if (KindOf(op) != OperandKind::String)
    {
        return Fail(errors, line.number, "PRINT_STRING needs a \"string\" operand");
    }

    std::string text;
    std::string error;

    if (!ParseString(op, text, error))
    {
        return Fail(errors, line.number, error);
    }

    if (text.size() > 255)
    {
        return Fail(errors, line.number, "String too long (max 255 bytes)");
    }

    code.push_back(OpPrintString);

    code.push_back((unsigned char)text.size());

    for (char c : text)
    {
        code.push_back((unsigned char)c);
    }

    return true;
}



// Одна инструкция -> байты. Возвращает false и пишет ошибку при неверной строке.
static bool EncodeInstruction(
    const SourceLine& line,
    const Context& ctx,
    std::vector<unsigned char>& code,
    std::vector<AsmError>& errors
)
{
    const std::string& m = line.mnemonic;

    int value = 0;
    unsigned char reg = 0;

    if (m == "MOV") return EncodeRegAlu(line, OpMovRegImm, OpMovRegReg, code, errors);
    if (m == "ADD") return EncodeRegAlu(line, OpAddRegImm, OpAddRegReg, code, errors);
    if (m == "SUB") return EncodeRegAlu(line, OpSubRegImm, OpSubRegReg, code, errors);
    if (m == "CMP") return EncodeRegAlu(line, OpCmpRegImm, OpCmpRegReg, code, errors);

    if (m == "WAIT")
    {
        if (!CheckCount(line, 0, errors)) return false;

        code.push_back(OpWait);

        return true;
    }

    if (m == "PRINT_CHAR")
    {
        if (!CheckCount(line, 1, errors)) return false;

        if (!GetNumber(line, line.operands[0], 0, 255, value, errors)) return false;

        code.push_back(OpPrintChar);
        code.push_back((unsigned char)value);

        return true;
    }

    if (m == "PRINT_STRING")
    {
        return EncodePrintString(line, code, errors);
    }

    if (m == "PRINT_REG")
    {
        if (!CheckCount(line, 1, errors)) return false;

        if (!GetRegister(line, line.operands[0], reg, errors)) return false;

        code.push_back(OpPrintReg);
        code.push_back(reg);

        return true;
    }

    if (m == "SYSCALL")
    {
        if (!CheckCount(line, 1, errors)) return false;

        if (!GetNumber(line, line.operands[0], 0, 255, value, errors)) return false;

        code.push_back(OpSyscall);
        code.push_back((unsigned char)value);

        return true;
    }

    // HALT в программах: декодер не знает 0xFF (это остановка ОС), поэтому
    // HALT — то же, что SYSCALL SYS_EXIT: выход с кодом EAX
    if (m == "HALT")
    {
        if (!CheckCount(line, 0, errors)) return false;

        code.push_back(OpSyscall);
        code.push_back(SysExit);

        return true;
    }

    if (m == "INC" || m == "DEC" || m == "PUSH" || m == "POP")
    {
        if (!CheckCount(line, 1, errors)) return false;

        if (!GetRegister(line, line.operands[0], reg, errors)) return false;

        unsigned char opcode =
            m == "INC" ? OpIncReg :
            m == "DEC" ? OpDecReg :
            m == "PUSH" ? OpPushReg : OpPopReg;

        code.push_back(opcode);
        code.push_back(reg);

        return true;
    }

    if (m == "JMP") return EncodeJump(line, OpJmp, ctx, code, errors);
    if (m == "JZ") return EncodeJump(line, OpJz, ctx, code, errors);
    if (m == "JNZ") return EncodeJump(line, OpJnz, ctx, code, errors);
    if (m == "CALL") return EncodeJump(line, OpCall, ctx, code, errors);

    if (m == "LOAD" || m == "STORE")
    {
        if (!CheckCount(line, 2, errors)) return false;

        if (!GetRegister(line, line.operands[0], reg, errors)) return false;

        // адрес абсолютный: 0x100..0x3FF задаёт RAM программы и стека
        if (!GetNumber(line, line.operands[1], 0, 0xFFFF, value, errors)) return false;

        code.push_back(m == "LOAD" ? OpLoadRegAddr : OpStoreRegAddr);
        code.push_back(reg);
        PutWord(code, (unsigned int)value);

        return true;
    }

    if (m == "RET")
    {
        if (!CheckCount(line, 0, errors)) return false;

        code.push_back(OpRet);

        return true;
    }

    return Fail(errors, line.number, "Unknown instruction '" + m + "'");
}



// Определяет метку на текущем смещении (только в первом проходе)
static void DefineLabel(
    Context& ctx,
    int number,
    const std::string& name,
    unsigned int offset,
    std::vector<AsmError>& errors
)
{
    unsigned char reg = 0;

    if (RegisterIndex(name, reg) || IsStackPointerName(name))
    {
        Fail(errors, number, "Label name " + OperandText(name) + " is a register");

        return;
    }

    if (ctx.labels.count(name) != 0)
    {
        Fail(errors, number, "Duplicate label " + OperandText(name));

        return;
    }

    ctx.labels[name] = offset;
}



// Один проход по всему тексту. В первом проходе ошибки строк не записываются,
// только дубликаты меток; во втором — все ошибки.
static void RunPass(
    const std::string& source,
    Context& ctx,
    std::vector<unsigned char>& code,
    std::vector<AsmError>& errors
)
{
    std::vector<AsmError> dropped;

    std::vector<AsmError>& instructionErrors = ctx.firstPass ? dropped : errors;

    int number = 0;

    size_t start = 0;

    while (start <= source.size())
    {
        number++;

        size_t end = source.find('\n', start);

        if (end == std::string::npos)
        {
            end = source.size();
        }

        std::string raw = source.substr(start, end - start);

        start = end + 1;

        if (!raw.empty() && raw.back() == '\r')
        {
            raw.pop_back();
        }

        std::string label;
        std::string error;

        SourceLine line;

        line.number = number;

        if (!ParseLine(raw, label, line, error))
        {
            if (!ctx.firstPass)
            {
                Fail(errors, number, error);
            }

            continue;
        }

        if (!label.empty() && ctx.firstPass)
        {
            DefineLabel(ctx, number, label, (unsigned int)code.size(), errors);
        }

        if (!line.mnemonic.empty())
        {
            EncodeInstruction(line, ctx, code, instructionErrors);
        }
    }
}



AssembleResult Assembler::Assemble(const std::string& source)
{
    AssembleResult result;

    Context ctx;

    std::vector<unsigned char> code;

    // проход 1: метки и размеры
    ctx.firstPass = true;

    RunPass(source, ctx, code, result.errors);

    code.clear();

    // проход 2: байты с известными адресами
    ctx.firstPass = false;

    RunPass(source, ctx, code, result.errors);

    if (result.errors.empty() && code.empty())
    {
        Fail(result.errors, 0, "Program is empty");
    }

    if (result.errors.empty() && code.size() > (size_t)MemoryMap::ProgramCapacity)
    {
        Fail(result.errors, 0,
            "Program too large: " + std::to_string(code.size()) +
            " bytes (limit " + std::to_string(MemoryMap::ProgramCapacity) + ")");
    }

    if (!result.errors.empty())
    {
        return result;
    }

    result.ok = true;

    result.exe = DimoExecutable::Build(code, 0);

    return result;
}



std::string Assembler::Describe(const AsmError& error)
{
    if (error.line <= 0)
    {
        return error.message;
    }

    return "Line " + std::to_string(error.line) + ": " + error.message;
}
