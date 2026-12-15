#ifndef TRACER_RUNTIME_HPP
#define TRACER_RUNTIME_HPP

#include <iostream>
#include <vector>
#include <string>
#include <sstream>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <utility>
#include <algorithm>
#include <nlohmann/json.hpp>
#include <xeus/xinterpreter.hpp>

struct VarState {
    std::string name;
    std::string type; // "var", "ptr", "ref", "arr_elem"
    std::string value;
    uintptr_t address;
    uintptr_t points_to;
};

struct HeapBlock {
    uintptr_t address;
    size_t size;
    bool alive;
    int alloc_step;
    int free_step;
    std::string preview;
};

struct ExecutionStep {
    int line;
    std::string func;
    std::vector<VarState> vars;
    std::vector<HeapBlock> heap;
};

class TracerRuntime {
public:
    static inline std::vector<ExecutionStep> steps;
    static inline std::vector<std::string> call_stack;
    static inline std::vector<std::pair<int, int>> line_map;
    static inline std::vector<HeapBlock> current_heap;
    static inline bool is_tracking_heap = false;
    static inline bool in_internal_alloc = false;

    static void clear() {
        in_internal_alloc = true;
        is_tracking_heap = false;
        steps.clear();
        call_stack.clear();
        line_map.clear();
        current_heap.clear();
        in_internal_alloc = false;
    }

    static void on_malloc(void* ptr, size_t size) {
        if (!is_tracking_heap || in_internal_alloc || !ptr) return;
        in_internal_alloc = true;
        uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
        int step_num = static_cast<int>(steps.size()) + 1;
        // Ако адресът е преизползван след предишен delete, обновяваме записа
        bool found = false;
        for (auto& b : current_heap) {
            if (b.address == addr) {
                b.size = size;
                b.alive = true;
                b.alloc_step = step_num;
                b.free_step = -1;
                found = true;
                break;
            }
        }
        if (!found) {
            current_heap.push_back({addr, size, true, step_num, -1, ""});
        }
        in_internal_alloc = false;
    }

    static void on_free(void* ptr) {
        if (!is_tracking_heap || in_internal_alloc || !ptr) return;
        in_internal_alloc = true;
        uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
        int step_num = static_cast<int>(steps.size()) + 1;
        for (auto& b : current_heap) {
            if (b.address == addr && b.alive) {
                b.alive = false;
                b.free_step = step_num;
                break;
            }
        }
        in_internal_alloc = false;
    }

    static void enter_func(const std::string& name, int line) {
        in_internal_alloc = true;
        call_stack.push_back(name);
        is_tracking_heap = true; // Активираме Heap проследяването чак при влизане в потребителска функция
        in_internal_alloc = false;
    }

    static void exit_func() {
        in_internal_alloc = true;
        if (!call_stack.empty()) {
            call_stack.pop_back();
        }
        if (call_stack.empty()) {
            is_tracking_heap = false; // Спираме проследяването след изход от последната функция
        }
        in_internal_alloc = false;
    }

    static void record_step(int line, const std::vector<VarState>& vars) {
        if (steps.size() >= 1000) return;
        in_internal_alloc = true;
        std::string current_func = call_stack.empty() ? "global" : call_stack.back();
        int real_line = line;
        for (const auto& p : line_map) {
            if (p.first == line) {
                real_line = p.second;
                break;
            }
        }

        // Обновяваме визуалната стойност на живите Heap блокове, ако указател сочи към тях
        for (auto& hb : current_heap) {
            if (!hb.alive) continue;
            for (const auto& v : vars) {
                if (v.type == "ptr" && v.points_to == hb.address && !v.value.empty()) {
                    // Записваме прочетената стойност от Heap адреса (ако е int/double/char)
                    if (hb.size == sizeof(int)) {
                        int val = *reinterpret_cast<int*>(hb.address);
                        hb.preview = std::to_string(val);
                    } else if (hb.size == sizeof(double)) {
                        double val = *reinterpret_cast<double*>(hb.address);
                        std::ostringstream oss; oss << val;
                        hb.preview = oss.str();
                    } else if (hb.size % sizeof(int) == 0 && hb.size > sizeof(int) && hb.size <= 40) {
                        size_t count = hb.size / sizeof(int);
                        int* arr = reinterpret_cast<int*>(hb.address);
                        std::ostringstream oss;
                        oss << "[";
                        for (size_t k = 0; k < count; ++k) {
                            oss << arr[k] << (k + 1 < count ? ", " : "");
                        }
                        oss << "]";
                        hb.preview = oss.str();
                    }
                }
            }
        }

        steps.push_back({real_line, current_func, vars, current_heap});
        in_internal_alloc = false;
    }

    template <typename T>
    static VarState make_var(const std::string& name, const T& val, const void* addr) {
        in_internal_alloc = true;
        std::ostringstream oss;
        oss << val;
        VarState vs{name, "var", oss.str(), reinterpret_cast<uintptr_t>(addr), 0};
        in_internal_alloc = false;
        return vs;
    }

    template <typename T>
    static VarState make_ref(const std::string& name, const T& val, const void* addr) {
        in_internal_alloc = true;
        std::ostringstream oss;
        oss << val;
        uintptr_t target_addr = reinterpret_cast<uintptr_t>(addr);
        // Уникален синтетичен ID за самата референция в Stack-а, но points_to сочи към оригиналната променлива
        VarState vs{name, "ref", oss.str(), target_addr ^ static_cast<uintptr_t>(0x9e3779b9), target_addr};
        in_internal_alloc = false;
        return vs;
    }

    template <typename T>
    static VarState make_ptr(const std::string& name, T* ptr, const void* addr) {
        in_internal_alloc = true;
        std::ostringstream oss;
        uintptr_t target = reinterpret_cast<uintptr_t>(ptr);
        if (target == 0) oss << "nullptr";
        else oss << "0x" << std::hex << target;
        VarState vs{name, "ptr", oss.str(), reinterpret_cast<uintptr_t>(addr), target};
        in_internal_alloc = false;
        return vs;
    }

    template <typename T>
    static std::vector<VarState> make_arr(const std::string& name, const T* arr, size_t size) {
        in_internal_alloc = true;
        std::vector<VarState> res;
        for (size_t i = 0; i < size; ++i) {
            std::ostringstream oss;
            oss << arr[i];
            res.push_back({
                name + "[" + std::to_string(i) + "]",
                "arr_elem",
                oss.str(),
                reinterpret_cast<uintptr_t>(&arr[i]),
                0
            });
        }
        in_internal_alloc = false;
        return res;
    }

    static std::string escape_json(const std::string& s) {
        std::string res;
        for (char c : s) {
            if (c == '"') res += "\\\"";
            else if (c == '\\') res += "\\\\";
            else if (c == '\n') res += "\\n";
            else res += c;
        }
        return res;
    }

    static std::string to_json() {
        in_internal_alloc = true;
        std::ostringstream out;
        out << "[";
        for (size_t i = 0; i < steps.size(); ++i) {
            out << "{\"line\":" << steps[i].line << ",\"func\":\"" << escape_json(steps[i].func) << "\",\"vars\":[";
            for (size_t j = 0; j < steps[i].vars.size(); ++j) {
                const auto& v = steps[i].vars[j];
                out << "{\"name\":\"" << escape_json(v.name) << "\",\"type\":\"" << v.type
                    << "\",\"value\":\"" << escape_json(v.value) << "\",\"address\":" << v.address
                    << ",\"points_to\":" << v.points_to << "}";
                if (j + 1 < steps[i].vars.size()) out << ",";
            }
            out << "],\"heap\":[";
            for (size_t k = 0; k < steps[i].heap.size(); ++k) {
                const auto& h = steps[i].heap[k];
                out << "{\"address\":" << h.address << ",\"size\":" << h.size
                    << ",\"alive\":" << (h.alive ? "true" : "false")
                    << ",\"alloc_step\":" << h.alloc_step
                    << ",\"free_step\":" << h.free_step
                    << ",\"preview\":\"" << escape_json(h.preview) << "\"}";
                if (k + 1 < steps[i].heap.size()) out << ",";
            }
            out << "]}";
            if (i + 1 < steps.size()) out << ",";
        }
        out << "]";
        std::string str = out.str();
        in_internal_alloc = false;
        return str;
    }

    static std::string render_html() {
        is_tracking_heap = false;
        in_internal_alloc = true;
        std::string uid = "memviz_" + std::to_string(reinterpret_cast<uintptr_t>(&steps)) + "_" + std::to_string(steps.size());
        std::string json_data = to_json();

        std::ostringstream html;
        html << R"HTML(
<div id=")HTML" << uid << R"HTML(" style="font-family: 'Segoe UI', system-ui, sans-serif; border: 1px solid #cbd5e1; border-radius: 10px; padding: 16px; background: #f8fafc; color: #0f172a; margin-top: 8px; position: relative;">
  <div style="display: flex; align-items: center; justify-content: space-between; margin-bottom: 12px; flex-wrap: wrap; gap: 8px;">
    <div style="font-weight: 700; font-size: 15px; color: #0f766e;">MemLens C++ — Stack, Heap & Pointer Visualizer</div>
    <div style="display: flex; align-items: center; gap: 6px;">
      <button class="mv-prev" style="padding: 5px 12px; border: 1px solid #94a3b8; border-radius: 5px; background: #fff; cursor: pointer; font-weight: 600;">◀ Назад</button>
      <span class="mv-step-label" style="font-size: 13px; font-weight: 700; min-width: 120px; text-align: center;">Стъпка 1 / 1</span>
      <button class="mv-next" style="padding: 5px 12px; border: 1px solid #0d9488; border-radius: 5px; background: #0d9488; color: #fff; cursor: pointer; font-weight: 600;">Напред ▶</button>
    </div>
  </div>

  <div class="mv-info" style="font-size: 12px; color: #334155; margin-bottom: 10px; background: #e2e8f0; padding: 6px 12px; border-radius: 5px;"></div>
  <div class="mv-alerts" style="margin-bottom: 10px;"></div>

  <!-- Главен двуколонен контейнер със SVG слой за стрелките отгоре -->
  <div class="mv-stage" style="position: relative; display: grid; grid-template-columns: 1fr 1fr; gap: 36px; align-items: start; padding: 8px 4px;">
    <svg class="mv-arrows" style="position: absolute; top: 0; left: 0; width: 100%; height: 100%; pointer-events: none; z-index: 10; overflow: visible;"></svg>

    <!-- Лява колона: STACK -->
    <div style="background: #ffffff; border: 1px solid #cbd5e1; border-radius: 8px; padding: 12px; min-height: 140px; z-index: 1;">
      <div style="font-size: 12px; font-weight: 800; letter-spacing: 0.05em; color: #0f766e; border-bottom: 2px solid #ccfbf1; padding-bottom: 6px; margin-bottom: 10px;">
        STACK MEMORY (Локални променливи)
      </div>
      <div class="mv-stack-cards" style="display: flex; flex-direction: column; gap: 10px;"></div>
    </div>

    <!-- Дясна колона: HEAP -->
    <div style="background: #ffffff; border: 1px solid #cbd5e1; border-radius: 8px; padding: 12px; min-height: 140px; z-index: 1;">
      <div style="font-size: 12px; font-weight: 800; letter-spacing: 0.05em; color: #b45309; border-bottom: 2px solid #fef3c7; padding-bottom: 6px; margin-bottom: 10px;">
        HEAP MEMORY (Динамична памет: new / delete)
      </div>
      <div class="mv-heap-cards" style="display: flex; flex-direction: column; gap: 10px;"></div>
    </div>
  </div>

  <script>
    (function() {
      const root = document.getElementById(")HTML" << uid << R"HTML(");
      const steps = )HTML" << json_data << R"HTML(;
      let idx = 0;

      const prevBtn = root.querySelector(".mv-prev");
      const nextBtn = root.querySelector(".mv-next");
      const stepLabel = root.querySelector(".mv-step-label");
      const infoDiv = root.querySelector(".mv-info");
      const alertsDiv = root.querySelector(".mv-alerts");
      const stackDiv = root.querySelector(".mv-stack-cards");
      const heapDiv = root.querySelector(".mv-heap-cards");
      const stageDiv = root.querySelector(".mv-stage");
      const svgLayer = root.querySelector(".mv-arrows");

      function highlightCellLine(lineNum) {
        const frame = window.frameElement;
        const cell = frame ? frame.closest('.jp-Cell') : root.closest('.jp-Cell');
        if (!cell) return;
        cell.querySelectorAll('.cm-line').forEach(el => { el.style.backgroundColor = ''; });
        const cmLines = cell.querySelectorAll('.jp-InputArea-editor .cm-line');
        const targetIdx = lineNum - 1;
        if (targetIdx >= 0 && targetIdx < cmLines.length) {
          cmLines[targetIdx].style.backgroundColor = '#fef08a';
          cmLines[targetIdx].style.transition = 'background-color 0.2s ease';
        }
      }

      function drawArrows(s) {
        svgLayer.innerHTML = `
          <defs>
            <marker id="arrow-ptr-${idx}" markerWidth="8" markerHeight="8" refX="7" refY="3.5" orient="auto">
              <polygon points="0 0, 8 3.5, 0 7" fill="#7c3aed" />
            </marker>
            <marker id="arrow-ref-${idx}" markerWidth="8" markerHeight="8" refX="7" refY="3.5" orient="auto">
              <polygon points="0 0, 8 3.5, 0 7" fill="#db2777" />
            </marker>
            <marker id="arrow-dead-${idx}" markerWidth="8" markerHeight="8" refX="7" refY="3.5" orient="auto">
              <polygon points="0 0, 8 3.5, 0 7" fill="#dc2626" />
            </marker>
          </defs>
        `;

        const stageRect = stageDiv.getBoundingClientRect();
        if (stageRect.width === 0) return;

        const sources = root.querySelectorAll("[data-points-to]");
        sources.forEach(srcEl => {
          const targetAddr = srcEl.getAttribute("data-points-to");
          const kind = srcEl.getAttribute("data-kind");
          if (!targetAddr || targetAddr === "0") return;

          const targetEl = root.querySelector(`[data-mem-addr="${targetAddr}"]`);
          if (!targetEl) return;

          const r1 = srcEl.getBoundingClientRect();
          const r2 = targetEl.getBoundingClientRect();
          const isDead = targetEl.getAttribute("data-dead") === "true";

          const x1 = r1.right - stageRect.left;
          const y1 = r1.top + r1.height / 2 - stageRect.top;
          const sameColumn = Math.abs(r1.left - r2.left) < 40;

          let x2, y2, pathD;
          if (sameColumn) {
            // Стрелка в същата колона (напр. указател в Stack към променлива в Stack) — дъга отдясно
            x2 = r2.right - stageRect.left;
            y2 = r2.top + r2.height / 2 - stageRect.top;
            const bulge = Math.max(x1, x2) + 28;
            pathD = `M ${x1} ${y1} C ${bulge} ${y1}, ${bulge} ${y2}, ${x2} ${y2}`;
          } else {
            // Стрелка от Stack към Heap — плавна S-крива между двете колони
            x2 = r2.left - stageRect.left;
            y2 = r2.top + r2.height / 2 - stageRect.top;
            const midX = (x1 + x2) / 2;
            pathD = `M ${x1} ${y1} C ${midX} ${y1}, ${midX} ${y2}, ${x2} ${y2}`;
          }

          const color = isDead ? "#dc2626" : (kind === "ref" ? "#db2777" : "#7c3aed");
          const marker = isDead ? `url(#arrow-dead-${idx})` : (kind === "ref" ? `url(#arrow-ref-${idx})` : `url(#arrow-ptr-${idx})`);
          const dash = (kind === "ref" || isDead) ? 'stroke-dasharray="5,3"' : '';

          const path = document.createElementNS("http://www.w3.org/2000/svg", "path");
          path.setAttribute("d", pathD);
          path.setAttribute("fill", "none");
          path.setAttribute("stroke", color);
          path.setAttribute("stroke-width", "2.2");
          if (dash) path.setAttribute("stroke-dasharray", "5,3");
          path.setAttribute("marker-end", marker);
          svgLayer.appendChild(path);
        });
      }

      function render() {
        if (!steps || steps.length === 0) {
          stepLabel.textContent = "Няма записани стъпки";
          infoDiv.textContent = "Няма проследени променливи в тази клетка.";
          return;
        }
        const s = steps[idx];
        const isLastStep = idx === steps.length - 1;
        const funcLabel = (s.func === "__student_cell__" || s.func === "global") ? "main (главна програма)" : s.func;
        stepLabel.textContent = `Стъпка ${idx + 1} от ${steps.length}`;
        infoDiv.innerHTML = `Функция: <b>${funcLabel}</b> | Ред: <b>${s.line}</b>`;
        prevBtn.disabled = idx === 0;
        nextBtn.disabled = isLastStep;

        const heapMap = {};
        (s.heap || []).forEach(h => { heapMap[h.address] = h; });

        const addrNameMap = {};
        s.vars.forEach(v => { addrNameMap[v.address] = v.name; });

        // Проверка за Memory Leaks и Dangling Pointers
        let alertsHtml = "";
        const leakedBlocks = (s.heap || []).filter(h => h.alive);
        if (isLastStep && leakedBlocks.length > 0) {
          alertsHtml += `
            <div style="background: #fef2f2; border: 1px solid #ef4444; color: #991b1b; padding: 8px 12px; border-radius: 6px; font-size: 13px; font-weight: 600; margin-bottom: 6px;">
              Memory Leak (изтичане на памет): Програмата приключи с ${leakedBlocks.length} неосвободен(и) блок(а) в Heap! Добави <code>delete</code> / <code>delete[]</code>.
            </div>`;
        }

        const danglingPtrs = s.vars.filter(v => v.type === "ptr" && v.points_to && heapMap[v.points_to] && !heapMap[v.points_to].alive);
        if (danglingPtrs.length > 0) {
          const names = danglingPtrs.map(p => `<code>${p.name}</code>`).join(", ");
          alertsHtml += `
            <div style="background: #fff7ed; border: 1px solid #f97316; color: #9a3412; padding: 8px 12px; border-radius: 6px; font-size: 13px; font-weight: 600;">
              Dangling Pointer (висящ указател): ${names} все още пази адреса на вече освободена памет! Задай <code>nullptr</code>.
            </div>`;
        }
        alertsDiv.innerHTML = alertsHtml;

        // Рендиране на STACK
        stackDiv.innerHTML = s.vars.map(v => {
          const hexAddr = "0x" + v.address.toString(16);
          const isPtr = v.type === "ptr";
          const isRef = v.type === "ref";
          const isArr = v.type === "arr_elem";

          const borderCol = isPtr ? "#7c3aed" : (isRef ? "#db2777" : (isArr ? "#0284c7" : "#0d9488"));
          const badgeBg = isPtr ? "#ede9fe" : (isRef ? "#fce7f3" : (isArr ? "#e0f2fe" : "#ccfbf1"));
          const badgeTxt = isPtr ? "POINTER" : (isRef ? "REFERENCE (&)" : (isArr ? "ARRAY" : "VAR"));

          let targetLabel = "";
          if ((isPtr || isRef) && v.points_to) {
            if (addrNameMap[v.points_to]) {
              targetLabel = ` → <b>${addrNameMap[v.points_to]}</b>`;
            } else if (heapMap[v.points_to]) {
              targetLabel = heapMap[v.points_to].alive ? ` → <b>Heap 0x${v.points_to.toString(16)}</b>` : ` → <b style="color:#dc2626;">FREED!</b>`;
            }
          }

          const ptrAttrs = (isPtr || isRef) && v.points_to ? `data-points-to="${v.points_to}" data-kind="${v.type}"` : "";

          return `
            <div data-mem-addr="${v.address}" ${ptrAttrs} style="border: 2px solid ${borderCol}; border-radius: 6px; background: #f8fafc; padding: 8px 12px; box-shadow: 0 1px 2px rgba(0,0,0,0.04);">
              <div style="display: flex; justify-content: space-between; align-items: center; gap: 6px;">
                <span style="font-weight: 700; font-family: monospace; font-size: 14px;">${v.name}</span>
                <span style="font-size: 10px; font-weight: 800; padding: 2px 6px; border-radius: 4px; background: ${badgeBg}; color: ${borderCol};">${badgeTxt}</span>
              </div>
              <div style="font-size: 17px; font-weight: 700; font-family: monospace; color: #0f172a; margin: 4px 0;">${v.value}</div>
              <div style="font-size: 11px; font-family: monospace; color: #64748b;">Адрес: ${hexAddr}${targetLabel}</div>
            </div>
          `;
        }).join("");

        // Рендиране на HEAP
        if (!s.heap || s.heap.length === 0) {
          heapDiv.innerHTML = `<div style="font-size: 12px; color: #94a3b8; font-style: italic; padding: 12px 4px;">Няма заделена динамична памет (new).</div>`;
        } else {
          heapDiv.innerHTML = s.heap.map(h => {
            const hexAddr = "0x" + h.address.toString(16);
            const isLeaked = isLastStep && h.alive;
            const borderCol = !h.alive ? "#94a3b8" : (isLeaked ? "#dc2626" : "#d97706");
            const bgCol = !h.alive ? "#f1f5f9" : (isLeaked ? "#fef2f2" : "#fffbeb");
            const badgeBg = !h.alive ? "#e2e8f0" : (isLeaked ? "#fee2e2" : "#fef3c7");
            const badgeTxt = !h.alive ? "FREED (delete)" : (isLeaked ? "MEMORY LEAK" : "ALLOCATED (new)");
            const opacity = !h.alive ? "0.7" : "1";

            return `
              <div data-mem-addr="${h.address}" data-dead="${!h.alive}" style="border: 2px ${!h.alive ? 'dashed' : 'solid'} ${borderCol}; border-radius: 6px; background: ${bgCol}; padding: 8px 12px; opacity: ${opacity};">
                <div style="display: flex; justify-content: space-between; align-items: center; gap: 6px;">
                  <span style="font-weight: 700; font-family: monospace; font-size: 13px; color: #1e293b;">Heap [${h.size} B]</span>
                  <span style="font-size: 10px; font-weight: 800; padding: 2px 6px; border-radius: 4px; background: ${badgeBg}; color: ${borderCol};">${badgeTxt}</span>
                </div>
                <div style="font-size: 16px; font-weight: 700; font-family: monospace; color: #0f172a; margin: 4px 0;">
                  ${!h.alive ? '<span style="text-decoration: line-through; color: #64748b;">освободена памет</span>' : (h.preview || 'заделен блок')}
                </div>
                <div style="font-size: 11px; font-family: monospace; color: #64748b;">Адрес: ${hexAddr} (стъпка ${h.alloc_step}${!h.alive ? ', изтрит на ' + h.free_step : ''})</div>
              </div>
            `;
          }).join("");
        }

        highlightCellLine(s.line);
        requestAnimationFrame(() => drawArrows(s));
      }

      prevBtn.onclick = () => { if (idx > 0) { idx--; render(); } };
      nextBtn.onclick = () => { if (idx < steps.length - 1) { idx++; render(); } };
      const ro = new ResizeObserver(() => {
        if (document.body.contains(root)) drawArrows(steps[idx]);
        else ro.disconnect();
      });
      ro.observe(stageDiv);
      render();
    })();
  </script>
</div>
)HTML";
        in_internal_alloc = false;
        return html.str();
    }
};

struct InternalAllocGuard {
    bool prev;
    InternalAllocGuard() : prev(TracerRuntime::in_internal_alloc) {
        TracerRuntime::in_internal_alloc = true;
    }
    ~InternalAllocGuard() {
        TracerRuntime::in_internal_alloc = prev;
    }
};

// Глобално прехващане на new / new[] / delete / delete[] за автоматично проследяване на Heap-а
void* operator new(std::size_t size) {
    if (size == 0) size = 1;
    void* p = std::malloc(size);
    if (!p) throw std::bad_alloc();
    TracerRuntime::on_malloc(p, size);
    return p;
}

void* operator new[](std::size_t size) {
    if (size == 0) size = 1;
    void* p = std::malloc(size);
    if (!p) throw std::bad_alloc();
    TracerRuntime::on_malloc(p, size);
    return p;
}

void operator delete(void* ptr) noexcept {
    TracerRuntime::on_free(ptr);
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept {
    TracerRuntime::on_free(ptr);
    std::free(ptr);
}

void operator delete[](void* ptr) noexcept {
    TracerRuntime::on_free(ptr);
    std::free(ptr);
}

void operator delete[](void* ptr, std::size_t) noexcept {
    TracerRuntime::on_free(ptr);
    std::free(ptr);
}

inline void show_memory_widget() {
    TracerRuntime::is_tracking_heap = false;
    InternalAllocGuard guard;
    nlohmann::json pub_data;
    pub_data["text/html"] = TracerRuntime::render_html();
    xeus::get_interpreter().display_data(
        std::move(pub_data),
        nlohmann::json::object(),
        nlohmann::json::object()
    );
}

#define SHOW_MEMORY() show_memory_widget()

#define __trace_enter_func(name, line) TracerRuntime::enter_func(name, line)
#define __trace_exit_func() TracerRuntime::exit_func()

inline void append_vars(std::vector<VarState>& target, const VarState& single) {
    InternalAllocGuard guard;
    target.push_back(single);
}
inline void append_vars(std::vector<VarState>& target, const std::vector<VarState>& list) {
    InternalAllocGuard guard;
    target.insert(target.end(), list.begin(), list.end());
}

template <typename... Args>
inline void __trace_step(int line, Args&&... args) {
    InternalAllocGuard guard;
    std::vector<VarState> all_vars;
    (append_vars(all_vars, std::forward<Args>(args)), ...);
    TracerRuntime::record_step(line, all_vars);
}

#define TRACE_VAR(x) TracerRuntime::make_var(#x, x, &x)
#define TRACE_REF(r) TracerRuntime::make_ref(#r, r, &r)
#define TRACE_PTR(p) TracerRuntime::make_ptr(#p, p, &p)
#define TRACE_ARR(a, n) TracerRuntime::make_arr(#a, a, n)

#endif
