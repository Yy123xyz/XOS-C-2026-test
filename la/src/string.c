#include "string.h"

void *memset(void *s, int c, size_t n) {
    unsigned char *p = (unsigned char *)s;
    unsigned char v = (unsigned char)c;

    while (n && ((unsigned long)p & 7UL)) {
        *p++ = v;
        n--;
    }
    if (n >= 8) {
        unsigned long w = v;

        w |= w << 8;
        w |= w << 16;
        w |= w << 32;
        {
            unsigned long *q = (unsigned long *)p;

            while (n >= 32) {
                q[0] = w;
                q[1] = w;
                q[2] = w;
                q[3] = w;
                q += 4;
                n -= 32;
            }
            while (n >= 8) {
                *q++ = w;
                n -= 8;
            }
            p = (unsigned char *)q;
        }
    }
    while (n--)
        *p++ = v;
    return s;
}

void *memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    unsigned long diff = (unsigned long)s ^ (unsigned long)d;

    /* 内核/用户拷贝大量走非对齐字节循环；icount 下每条指令都计入
     * 虚钟，这里按共同对齐度做 8 字节/4 字节块拷贝。两个指针低 3 位
     * 相同时，先补头字节对齐，再整字搬运，尾部字节收尾。 */
    if ((diff & 7UL) == 0) {
        while (n && ((unsigned long)d & 7UL)) {
            *d++ = *s++;
            n--;
        }
        if (n >= 8) {
            unsigned long *dw = (unsigned long *)d;
            const unsigned long *sw = (const unsigned long *)s;

            while (n >= 32) {
                dw[0] = sw[0];
                dw[1] = sw[1];
                dw[2] = sw[2];
                dw[3] = sw[3];
                dw += 4;
                sw += 4;
                n -= 32;
            }
            while (n >= 8) {
                *dw++ = *sw++;
                n -= 8;
            }
            d = (unsigned char *)dw;
            s = (const unsigned char *)sw;
        }
    } else if ((diff & 3UL) == 0) {
        while (n && ((unsigned long)d & 3UL)) {
            *d++ = *s++;
            n--;
        }
        if (n >= 4) {
            unsigned int *dw = (unsigned int *)d;
            const unsigned int *sw = (const unsigned int *)s;

            while (n >= 16) {
                dw[0] = sw[0];
                dw[1] = sw[1];
                dw[2] = sw[2];
                dw[3] = sw[3];
                dw += 4;
                sw += 4;
                n -= 16;
            }
            while (n >= 4) {
                *dw++ = *sw++;
                n -= 4;
            }
            d = (unsigned char *)dw;
            s = (const unsigned char *)sw;
        }
    }
    while (n--)
        *d++ = *s++;
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;
    while (n--) {
        if (*x != *y)
            return (int)*x - (int)*y;
        x++;
        y++;
    }
    return 0;
}

size_t strlen(const char *s) {
    size_t n = 0;
    while (s[n])
        n++;
    return n;
}

int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n) {
    while (n && *a && *a == *b) {
        a++;
        b++;
        n--;
    }
    if (n == 0)
        return 0;
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}
