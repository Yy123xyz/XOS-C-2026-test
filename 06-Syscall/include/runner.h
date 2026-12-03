#ifndef RUNNER_H
#define RUNNER_H

/*
 * 扫描 EXT4 根目录里的 xxxx_testcode.sh，串行运行其中的测试 ELF，
 * 并按评测要求输出：
 *   ##### OS COMP TEST GROUP START xxxx #####
 *   ##### OS COMP TEST GROUP END xxxx #####
 */
int runner_has_tests(void);
void run_tests_from_disk(void);

#endif /* RUNNER_H */
