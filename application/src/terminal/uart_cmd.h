/*
 * uart_cmd.h - host command service (USART1, 115200)
 *
 * uartCmdPoll() is called periodically (scheduler 10 ms thread): the UART ISR
 * fills a ring buffer, lines are parsed as ASCII commands.
 */

#ifndef UART_CMD_H
#define UART_CMD_H

/* Process one period: parse and run a line (idempotent, inits UART once). */
void uartCmdPoll(void);

/* 串口输入诊断：收到的字节总数 / 已执行的行数（用于判断 RX 是否真的在进数据）*/
void uartCmdGetStats(uint32_t *bytes, uint32_t *lines);

/* UART 错误(ORE 等)累计次数 */
uint32_t uartCmdGetErrors(void);

/* DFU upload in progress (other printk threads stay quiet to avoid contention). */
bool uartCmdDfuActive(void);

#endif /* UART_CMD_H */
