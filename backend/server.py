import subprocess
import tempfile
import os
import re
from fastapi import FastAPI
from fastapi.middleware.cors import CORSMiddleware
from pydantic import BaseModel

app = FastAPI()

app.add_middleware(
    CORSMiddleware,
    allow_origins=["*"],
    allow_methods=["*"],
    allow_headers=["*"],
)

INSTRUMENTER_BIN = os.path.expanduser("~/browser-cpp/cpp_tracer/build/cpp-instrumenter")
RUNTIME_HEADER_PATH = os.path.expanduser("~/browser-cpp/notebooks/tracer_runtime.hpp")

def get_runtime_header() -> str:
    with open(RUNTIME_HEADER_PATH, "r", encoding="utf-8") as f:
        return f.read()

class CodeRequest(BaseModel):
    code: str

def split_code_parts(code: str):
    """Отделя #include директивите, дефинициите на функции и обикновените редове, като пази оригиналните номера на редовете."""
    lines = code.splitlines()
    include_lines = []
    func_lines = []
    main_lines = []
    
    brace_depth = 0
    in_function = False
    func_pattern = re.compile(r'^\s*(?:void|int|double|float|char|bool|long|short|auto|std::\w+)\s+\w+\s*\([^;]*\)\s*\{?\s*$')

    for orig_line_no, line in enumerate(lines, start=1):
        stripped = line.strip()
        if stripped.startswith('#include'):
            if 'tracer_runtime.hpp' not in stripped:
                include_lines.append((orig_line_no, line))
            continue

        if not in_function and brace_depth == 0 and func_pattern.match(line):
            in_function = True
            func_lines.append((orig_line_no, line))
            brace_depth += line.count('{') - line.count('}')
            continue

        if in_function:
            func_lines.append((orig_line_no, line))
            brace_depth += line.count('{') - line.count('}')
            if brace_depth <= 0 and '{' in "".join(l for _, l in func_lines):
                in_function = False
                brace_depth = 0
        else:
            main_lines.append((orig_line_no, line))

    # Сглобяваме wrapped_code ред по ред и записваме кой нов ред на кой оригинален ред отговаря
    wrapped_lines = []
    line_map = {}  # new_line_no -> orig_line_no

    for orig_no, text in include_lines:
        wrapped_lines.append(text)
        line_map[len(wrapped_lines)] = orig_no

    for orig_no, text in func_lines:
        wrapped_lines.append(text)
        line_map[len(wrapped_lines)] = orig_no

    wrapped_lines.append("void __student_cell__() {")
    line_map[len(wrapped_lines)] = 1

    for orig_no, text in main_lines:
        wrapped_lines.append(text)
        line_map[len(wrapped_lines)] = orig_no

    wrapped_lines.append("}")
    line_map[len(wrapped_lines)] = len(lines) or 1

    includes_code = "\n".join(text for _, text in include_lines)
    wrapped_code = "\n".join(wrapped_lines) + "\n"
    return includes_code, wrapped_code, line_map

@app.post("/instrument")
def instrument_code(req: CodeRequest):
    includes_code, wrapped_code, line_map = split_code_parts(req.code)

    with tempfile.NamedTemporaryFile(suffix=".cpp", mode="w", delete=False) as tmp:
        tmp.write(wrapped_code)
        tmp_path = tmp.name

    try:
        res = subprocess.run(
            [INSTRUMENTER_BIN, tmp_path, "--"],
            capture_output=True,
            text=True,
            timeout=5
        )
        instrumented = res.stdout

        # Разделяме инструментираните функции от тялото на __student_cell__()
        lines = instrumented.splitlines()
        out_funcs = []
        out_body = []
        inside_student_cell = False
        cell_brace_depth = 0

        for line in lines:
            if line.strip().startswith('#include'):
                continue
            if "void __student_cell__()" in line:
                inside_student_cell = True
                cell_brace_depth += line.count('{') - line.count('}')
                continue
            if inside_student_cell:
                cell_brace_depth += line.count('{') - line.count('}')
                if cell_brace_depth <= 0:
                    inside_student_cell = False
                    continue
                out_body.append(line)
            else:
                out_funcs.append(line)
        
        map_entries = ", ".join(f"{{{k}, {v}}}" for k, v in line_map.items())

        final_code = (
            get_runtime_header() + "\n"
            + (includes_code + "\n" if includes_code else "")
            + "\n".join(out_funcs) + "\n"
            + 'TracerRuntime::clear();\n'
            + f'TracerRuntime::line_map = {{{map_entries}}};\n'
            + '{\n'
            + "\n".join(out_body)
            + '\n}\nSHOW_MEMORY();\n'
        )
        return {"instrumented_code": final_code, "stderr": res.stderr}
    finally:
        if os.path.exists(tmp_path):
            os.remove(tmp_path)