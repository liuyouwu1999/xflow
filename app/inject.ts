// 注入辅助：把可单测的纯函数源码写进页面脚本。
//
// node 原生 strip-types 加载 .ts 后，Function.prototype.toString() 得到的已是去掉类型的
// JS 源码（实测：类型标注被替换成等长空白），所以被注入的函数只能用可擦除语法。
// 用法见 drawer_script.ts（界面纯逻辑在 ui_logic.ts）。
export function fnSource(f: Function): string {
  return f.toString();
}
