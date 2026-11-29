import { resultLength, runContract } from "../../../sdk/index";
import { RouterConformanceContract } from "./contract";

const CONTRACT = new RouterConformanceContract();

export function contractAbort(_message: usize, _fileName: usize, _line: u32, _column: u32): void {
  unreachable();
}

export function exc_invoke(length: i32): i32 {
  return runContract(CONTRACT, length);
}

export function exc_result_len(): i32 {
  return resultLength();
}
