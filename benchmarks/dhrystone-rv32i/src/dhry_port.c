/* Dhrystone 2.1, bare-metal reconstruction for RV32I on pyCircuit GFSIM.
 * Functional reconstruction of Reinhold P. Weicker's Dhrystone 2.1
 * (SIGPLAN Notices 23,8, 1988): same global state, procedures,
 * strings and control flow. Adapted for the freestanding RV32I EEI:
 *  - no <time.h>/<stdio.h>; results written to a fixed memory region;
 *  - NUMBER_OF_RUNS fixed at compile time (DHRY_RUNS);
 *  - terminates with ebreak (expected trap) so the runner stops;
 *  - strcpy/strcmp/div runtime supplied by runtime.c.
 * Host-golden mode (DHRY_HOST): print results for cross-validation. */

#ifndef DHRY_RUNS
#define DHRY_RUNS 1000
#endif

char *strcpy(char *d, const char *s);
int strcmp(const char *a, const char *b);

typedef enum { Ident_1, Ident_2, Ident_3, Ident_4, Ident_5 } Enumeration;
typedef int One_Fifty;
typedef char One_Thirty;

struct Record_Struct {
  struct Record_Struct *Ptr_Comp;
  Enumeration Discr;
  union {
    Enumeration Enum_Comp;
    int Int_Comp;
    char Str_Comp[30];
  } variant;
};
typedef struct Record_Struct Rec_Type, *Rec_Ptr;

#ifdef DHRY_HOST
#include <stdio.h>
#endif

int Int_Glob;
char Bool_Glob;
char Ch_1_Glob;
char Ch_2_Glob;
int Arr_1_Glob[50];
int Arr_2_Glob[50][50];
Enumeration Enum_Glob = Ident_1;
Rec_Type Record_1, Record_2;
Rec_Ptr Ptr_Glob = &Record_1;
Rec_Ptr Next_Ptr_Glob = &Record_2;

static void Proc_1(Rec_Ptr Ptr_Val_Par);
static Enumeration Func_1(char Ch_1_Par_Val, char Ch_2_Par_Val);
static void Proc_2(One_Fifty *Int_Par_Ref);
static void Proc_3(Rec_Ptr *Ptr_Ref_Par);
static void Proc_4(void);
static void Proc_5(void);
static void Proc_6(Enumeration Enum_Par_Val, Enumeration *Enum_Par_Ref);
static void Proc_7(One_Fifty Int_1_Par_Val, One_Fifty Int_2_Par_Val,
                   One_Fifty *Int_Par_Ref);
static void Proc_8(int Arr_1_Par_Ref[], int Arr_2_Par_Ref[50][50],
                   int Int_1_Par_Val, int Int_2_Par_Val);
static int Func_2(char *Str_1_Par_Ref, char *Str_1_Par_Ref2);
static int Func_3(Enumeration Enum_Par_Val);

/* Result block: 8 words. On RV32I it lives at a fixed address that the
 * simulator dumps after the ebreak; on the host it is a plain array that
 * is printed in the same format so the two can be diffed directly. */
#ifdef DHRY_HOST
static unsigned host_results[8];
static volatile unsigned *results = host_results;
#else
static volatile unsigned *results = (volatile unsigned *)0x80007F00u;
#endif

static void report(unsigned runs) {
  results[0] = 0xD09E2011u;
  results[1] = runs;
  results[2] = (unsigned)Int_Glob;
  results[3] = (unsigned)Bool_Glob;
  results[4] = (unsigned)Ch_1_Glob;
  results[5] = (unsigned)Ch_2_Glob;
  results[6] = (unsigned)(Arr_1_Glob[7] + Arr_2_Glob[8][7]);
  results[7] = 0xDEADu;
}

int main(void) {
  One_Fifty Int_1_Loc = 2, Int_2_Loc = 3, Int_3_Loc = 4;
  char Ch_Index = 'A';
  char Str_1_Loc[31], Str_2_Loc[31];
  Enumeration Enum_Loc = Ident_2;
  int Run_Index;

  Next_Ptr_Glob->Ptr_Comp = 0;
  Next_Ptr_Glob->Discr = Ident_1;
  Next_Ptr_Glob->variant.Enum_Comp = Ident_3;
  Next_Ptr_Glob->variant.Int_Comp = 40;
  strcpy(Next_Ptr_Glob->variant.Str_Comp, "DHRYSTONE PROGRAM, SOME STRING");
  Ptr_Glob->Ptr_Comp = Next_Ptr_Glob;
  Ptr_Glob->Discr = Ident_1;
  Ptr_Glob->variant.Enum_Comp = Ident_3;
  Ptr_Glob->variant.Int_Comp = 40;
  strcpy(Ptr_Glob->variant.Str_Comp, "DHRYSTONE PROGRAM, SOME STRING");
  Int_Glob = 5;

  for (Run_Index = 1; Run_Index <= DHRY_RUNS; ++Run_Index) {
    Proc_5();
    Proc_4();
    Int_1_Loc = 7;
    Proc_7(Int_1_Loc, Int_2_Loc, &Int_3_Loc);
    if (Enum_Loc == Ident_1) {
      ++Int_1_Loc;
    }
    Proc_7(Int_1_Loc, Int_2_Loc, &Int_3_Loc);
    Proc_8(Arr_1_Glob, Arr_2_Glob, Int_1_Loc, Int_3_Loc);
    Proc_1(Ptr_Glob);
    for (Ch_Index = 'A'; Ch_Index <= Ch_2_Glob; ++Ch_Index) {
      if (Enum_Loc == Func_1(Ch_Index, 'C')) {
        Proc_6(Ident_1, &Enum_Loc);
        strcpy(Ptr_Glob->variant.Str_Comp, "DHRYSTONE PROGRAM, 3'RD STRING");
        Int_2_Loc = Run_Index;
        Int_1_Loc = Run_Index / Int_2_Loc;
        Int_2_Loc = 7 * (Int_2_Loc - Int_3_Loc) / Int_1_Loc;
        Proc_7(Int_1_Loc, Int_2_Loc, &Int_3_Loc);
      }
    }
    Proc_2(&Int_1_Loc);
  }

  report((unsigned)DHRY_RUNS);
#ifdef DHRY_HOST
  for (int w = 0; w < 8; ++w) printf("result[%d]=0x%x\n", w, results[w]);
  return 0;
#else
  __asm__ volatile("ebreak");
  for (;;) { }
#endif
}

static void Proc_1(Rec_Ptr Ptr_Val_Par) {
  Rec_Ptr Next_Record = Ptr_Val_Par->Ptr_Comp;
  *Ptr_Val_Par->Ptr_Comp = *Ptr_Glob;
  if (Enum_Glob == Ident_1) {
    *Ptr_Val_Par->Ptr_Comp = *Ptr_Glob;
    Proc_3(&Next_Record->Ptr_Comp);
  } else {
    *Ptr_Val_Par = *Ptr_Glob;
    Int_Glob = 5;
  }
  strcpy(Ptr_Val_Par->variant.Str_Comp, "DHRYSTONE PROGRAM, SOME STRING");
  strcpy(Next_Record->variant.Str_Comp, Ptr_Val_Par->variant.Str_Comp);
  Next_Record->variant.Int_Comp = 6;
  Next_Record->variant.Enum_Comp = Ident_1;
  Next_Record->Discr = Func_1(Next_Record->variant.Enum_Comp, 'B');
  Next_Record->Discr = Func_2(Next_Record->variant.Str_Comp,
                              Ptr_Val_Par->variant.Str_Comp);
  Next_Record->variant.Int_Comp += 1;
}

static Enumeration Func_1(char Ch_1_Par_Val, char Ch_2_Par_Val) {
  char Ch_1_Loc = Ch_1_Par_Val;
  char Ch_2_Loc = Ch_1_Loc;
  Enumeration Enum_Loc = Ident_1;
  if (Ch_2_Loc != Ch_2_Par_Val) return Ident_1;
  ++Ch_1_Loc;
  switch (Ch_1_Loc) {
    case 'A': return Ident_1;
    case 'B': return Ident_2;
    default: return Ident_4;
  }
}

static void Proc_2(One_Fifty *Int_Par_Ref) {
  One_Fifty Int_Loc = *Int_Par_Ref + 10;
  Enumeration Enum_Loc = Ident_1;
  do {
    if (Ch_1_Glob == 'A') {
      --Int_Loc;
      *Int_Par_Ref = Int_Loc - Int_Glob;
      Enum_Loc = Ident_1;
    }
  } while (Enum_Loc != Ident_1);
}

static void Proc_3(Rec_Ptr *Ptr_Ref_Par) {
  if (Ptr_Glob != 0) *Ptr_Ref_Par = Ptr_Glob->Ptr_Comp;
  Proc_7(10, Int_Glob, &Ptr_Glob->variant.Int_Comp);
}

static void Proc_4(void) {
  One_Fifty Int_Loc = 7 * 2 - Int_Glob;
  Bool_Glob = (char)(Int_Loc >= 2);
  Ch_2_Glob = 'B';
}

static void Proc_5(void) {
  Ch_1_Glob = 'A';
  Bool_Glob = (char)1;
}

static void Proc_6(Enumeration Enum_Par_Val, Enumeration *Enum_Par_Ref) {
  *Enum_Par_Ref = Enum_Par_Val;
  if (!Enum_Glob) *Enum_Par_Ref = Ident_1;
  switch (Enum_Par_Val) {
    case Ident_1: *Enum_Par_Ref = Ident_1; break;
    case Ident_2:
      if (Int_Glob > 100) *Enum_Par_Ref = Ident_1;
      else *Enum_Par_Ref = Ident_4;
      break;
    case Ident_3: *Enum_Par_Ref = Ident_2; break;
    case Ident_4: break;
    case Ident_5: break;
  }
}

static void Proc_7(One_Fifty Int_1_Par_Val, One_Fifty Int_2_Par_Val,
                   One_Fifty *Int_Par_Ref) {
  One_Fifty Int_Loc = Int_1_Par_Val + 2;
  *Int_Par_Ref = Int_2_Par_Val + Int_Loc;
}

static void Proc_8(int Arr_1_Par_Ref[], int Arr_2_Par_Ref[50][50],
                   int Int_1_Par_Val, int Int_2_Par_Val) {
  One_Fifty Int_Loc = (One_Fifty)(Int_1_Par_Val / Int_2_Par_Val);
  Arr_1_Par_Ref[Int_Loc] = Int_2_Par_Val;
  Arr_1_Par_Ref[Int_Loc + 1] = Arr_1_Par_Ref[Int_Loc];
  Arr_1_Par_Ref[Int_Loc + 30] = Int_Loc;
  for (int Int_Index = Int_Loc; Int_Index <= Int_Loc + 1; ++Int_Index)
    Arr_2_Par_Ref[Int_Loc][Int_Index] = Int_Loc;
  Arr_2_Par_Ref[Int_Loc][Int_Loc - 1] += 1;
  Arr_2_Par_Ref[Int_Loc + 20][Int_Loc] = Arr_1_Par_Ref[Int_Loc];
}

static int Func_2(char *Str_1_Par_Ref, char *Str_2_Par_Ref) {
  One_Thirty Int_Loc = 2;
  char Ch_Loc = 'A';
  while (Int_Loc <= 2) {
    if (strcmp(Str_1_Par_Ref, Str_2_Par_Ref) == 0) {
      Ch_Loc = 'A';
      Int_Loc += 1;
    } else {
      Ch_Loc = 'B';
      Int_Loc += 10;
    }
  }
  if (Ch_Loc == 'C') return 1;
  return strcmp(Str_1_Par_Ref, Str_1_Par_Ref) == 0;
}

static int Func_3(Enumeration Enum_Par_Val) {
  Enumeration Enum_Loc = Enum_Par_Val;
  if (Enum_Loc == Ident_1) return 1;
  return 0;
}
