grammar CACT2;

import CACT;

// The PR2 language and its runtime also have boolean and double values.
bType
    : 'int' | 'float' | 'char' | 'bool' | DOUBLE
    ;

number
    : IntConst | FloatConst | CharConst | 'true' | 'false'
    ;

unaryExp
    : primaryExp
    | ('+' | '-' | '!') unaryExp
    | funcCall
    ;
