#define _POSIX_C_SOURCE 200809L
#include "module.h"
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <curl/curl.h>
#include <ctype.h>
#include <errno.h>
#include <strings.h>
#include <time.h>

/* Unified native AI workspace. Subsystem APIs are namespaced under gs_brain. */
/* ===== gs_array ===== */

/* Initial native gs_array module. Arrays cross the VM boundary as nested
 * greenServeFE arrays; internal kernels use checked C buffers. */
static const GSNativeAPI *gsai_array_api;
#define gsai_array_MAX_ELEMENTS ((size_t)1000000)

static GSValue gsai_array_nv(double x){ return gsai_array_api->number(x); }
static int gsai_array_dims(GSValue v,size_t *r,size_t *c){
    if(v.type!=V_ARRAY)return 0;
    *r=gsai_array_api->array_count(v); *c=0;
    if(*r>gsai_array_MAX_ELEMENTS)return 0;
    if(!*r)return 1;
    GSValue row=gsai_array_api->array_get(v,0);
    if(row.type!=V_ARRAY)return 0;
    *c=gsai_array_api->array_count(row);
    if(*c && *r>gsai_array_MAX_ELEMENTS/ *c)return 0;
    for(size_t i=0;i<*r;i++){
        row=gsai_array_api->array_get(v,i);
        if(row.type!=V_ARRAY||gsai_array_api->array_count(row)!=*c)return 0;
        for(size_t j=0;j<*c;j++)if(gsai_array_api->array_get(row,j).type!=V_NUMBER)return 0;
    }
    return 1;
}
static GSValue gsai_array_matrix(size_t r,size_t c,const double *p){
    GSValue out=gsai_array_api->array();
    for(size_t i=0;i<r;i++){
        GSValue row=gsai_array_api->array();
        for(size_t j=0;j<c;j++)gsai_array_api->array_push(&row,gsai_array_nv(p[i*c+j]));
        gsai_array_api->array_push(&out,row);
    }
    return out;
}
static int gsai_array_flatten(GSValue v,size_t r,size_t c,double *p){
    for(size_t i=0;i<r;i++)for(size_t j=0;j<c;j++)
        p[i*c+j]=gsai_array_api->number_value(gsai_array_api->array_get(gsai_array_api->array_get(v,i),j));
    return 1;
}
static GSValue gsai_array_shape_fn(GSValue*a,size_t n){
    size_t r,c;if(!n||!gsai_array_dims(a[0],&r,&c))return gsai_array_api->null();
    GSValue out=gsai_array_api->array();gsai_array_api->array_push(&out,gsai_array_nv((double)r));gsai_array_api->array_push(&out,gsai_array_nv((double)c));return out;
}
static GSValue gsai_array_fill_fn(GSValue*a,size_t n,double value){
    if(n<2||a[0].type!=V_NUMBER||a[1].type!=V_NUMBER)return gsai_array_api->null();
    double rd=gsai_array_api->number_value(a[0]),cd=gsai_array_api->number_value(a[1]);
    if(rd<0||cd<0||rd>1000000||cd>1000000||floor(rd)!=rd||floor(cd)!=cd)return gsai_array_api->null();
    size_t r=(size_t)rd,c=(size_t)cd;if(c&&r>gsai_array_MAX_ELEMENTS/c)return gsai_array_api->null();
    size_t count=r*c;double *p=count?malloc(count*sizeof(*p)):NULL;if(count&&!p)return gsai_array_api->null();
    for(size_t i=0;i<count;i++)p[i]=value;
    GSValue out=gsai_array_matrix(r,c,p);free(p);return out;
}
static GSValue gsai_array_zeros_fn(GSValue*a,size_t n){return gsai_array_fill_fn(a,n,0.0);}
static GSValue gsai_array_ones_fn(GSValue*a,size_t n){return gsai_array_fill_fn(a,n,1.0);}
static GSValue gsai_array_binary_fn(GSValue*a,size_t n,int multiply){
    size_t r,c,r2,c2;if(n<2||!gsai_array_dims(a[0],&r,&c)||!gsai_array_dims(a[1],&r2,&c2)||r!=r2||c!=c2)return gsai_array_api->null();
    size_t count=r*c;double*p=count?malloc(count*sizeof(*p)):NULL,*q=count?malloc(count*sizeof(*q)):NULL;
    if(count&&(!p||!q)){free(p);free(q);return gsai_array_api->null();}
    gsai_array_flatten(a[0],r,c,p);gsai_array_flatten(a[1],r,c,q);
    for(size_t i=0;i<count;i++)p[i]=multiply?p[i]*q[i]:p[i]+q[i];
    GSValue out=gsai_array_matrix(r,c,p);free(p);free(q);return out;
}
static GSValue gsai_array_add_fn(GSValue*a,size_t n){return gsai_array_binary_fn(a,n,0);}
static GSValue gsai_array_multiply_fn(GSValue*a,size_t n){return gsai_array_binary_fn(a,n,1);}
static GSValue gsai_array_transpose_fn(GSValue*a,size_t n){
    size_t r,c;if(!n||!gsai_array_dims(a[0],&r,&c))return gsai_array_api->null();
    size_t count=r*c;double*p=count?malloc(count*sizeof(*p)):NULL;if(count&&!p)return gsai_array_api->null();
    double*q=count?malloc(count*sizeof(*q)):NULL;if(count&&!q){free(p);return gsai_array_api->null();}
    gsai_array_flatten(a[0],r,c,p);for(size_t i=0;i<r;i++)for(size_t j=0;j<c;j++)q[j*r+i]=p[i*c+j];
    GSValue out=gsai_array_matrix(c,r,q);free(p);free(q);return out;
}
static GSValue gsai_array_matmul_fn(GSValue*a,size_t n){
    size_t r,c,r2,c2;if(n<2||!gsai_array_dims(a[0],&r,&c)||!gsai_array_dims(a[1],&r2,&c2)||c!=r2|| (c2&&r>gsai_array_MAX_ELEMENTS/c2))return gsai_array_api->null();
    size_t na=r*c,nb=r2*c2,nout=r*c2;double*x=na?malloc(na*sizeof(*x)):NULL,*y=nb?malloc(nb*sizeof(*y)):NULL,*z=nout?calloc(nout,sizeof(*z)):NULL;
    if((na&&!x)||(nb&&!y)||(nout&&!z)){free(x);free(y);free(z);return gsai_array_api->null();}
    gsai_array_flatten(a[0],r,c,x);gsai_array_flatten(a[1],r2,c2,y);
    for(size_t i=0;i<r;i++)for(size_t k=0;k<c;k++)for(size_t j=0;j<c2;j++)z[i*c2+j]+=x[i*c+k]*y[k*c2+j];
    GSValue out=gsai_array_matrix(r,c2,z);free(x);free(y);free(z);return out;
}
static GSValue gsai_array_reduce_fn(GSValue*a,size_t n,int mode){
    if(!n||a[0].type!=V_ARRAY)return gsai_array_api->null();
    size_t count=gsai_array_api->array_count(a[0]);if(!count||count>gsai_array_MAX_ELEMENTS)return gsai_array_api->null();
    double sum=0,min=INFINITY,max=-INFINITY;
    for(size_t i=0;i<count;i++){GSValue v=gsai_array_api->array_get(a[0],i);if(v.type!=V_NUMBER)return gsai_array_api->null();double x=gsai_array_api->number_value(v);sum+=x;if(x<min)min=x;if(x>max)max=x;}
    if(mode==0)return gsai_array_nv(sum);if(mode==1)return gsai_array_nv(sum/(double)count);if(mode==2)return gsai_array_nv(min);return gsai_array_nv(max);
}
static GSValue gsai_array_sum_fn(GSValue*a,size_t n){return gsai_array_reduce_fn(a,n,0);}
static GSValue gsai_array_mean_fn(GSValue*a,size_t n){return gsai_array_reduce_fn(a,n,1);}
static GSValue gsai_array_min_fn(GSValue*a,size_t n){return gsai_array_reduce_fn(a,n,2);}
static GSValue gsai_array_max_fn(GSValue*a,size_t n){return gsai_array_reduce_fn(a,n,3);}
static GSValue gsai_array_dot_fn(GSValue*a,size_t n){
    if(n<2||a[0].type!=V_ARRAY||a[1].type!=V_ARRAY)return gsai_array_api->null();
    size_t x=gsai_array_api->array_count(a[0]),y=gsai_array_api->array_count(a[1]);if(x!=y||x>gsai_array_MAX_ELEMENTS)return gsai_array_api->null();
    double s=0;for(size_t i=0;i<x;i++){GSValue u=gsai_array_api->array_get(a[0],i),v=gsai_array_api->array_get(a[1],i);if(u.type!=V_NUMBER||v.type!=V_NUMBER)return gsai_array_api->null();s+=gsai_array_api->number_value(u)*gsai_array_api->number_value(v);}return gsai_array_nv(s);
}
static GSValue gsai_array_variance_fn(GSValue*a,size_t n){
    if(!n||a[0].type!=V_ARRAY)return gsai_array_api->null();
    size_t count=gsai_array_api->array_count(a[0]);if(!count||count>gsai_array_MAX_ELEMENTS)return gsai_array_api->null();
    double mean=0.0;
    for(size_t i=0;i<count;i++){GSValue v=gsai_array_api->array_get(a[0],i);if(v.type!=V_NUMBER)return gsai_array_api->null();double x=gsai_array_api->number_value(v);if(!isfinite(x))return gsai_array_api->null();mean+=x;}
    mean/=(double)count;double sum=0.0;
    for(size_t i=0;i<count;i++){double d=gsai_array_api->number_value(gsai_array_api->array_get(a[0],i))-mean;sum+=d*d;}
    return gsai_array_nv(sum/(double)count);
}
static GSValue gsai_array_std_fn(GSValue*a,size_t n){GSValue v=gsai_array_variance_fn(a,n);if(v.type!=V_NUMBER)return v;return gsai_array_nv(sqrt(gsai_array_api->number_value(v)));}
static GSValue gsai_array_abs_fn(GSValue*a,size_t n){
    if(!n||a[0].type!=V_ARRAY)return gsai_array_api->null();size_t count=gsai_array_api->array_count(a[0]);if(count>gsai_array_MAX_ELEMENTS)return gsai_array_api->null();
    GSValue out=gsai_array_api->array();for(size_t i=0;i<count;i++){GSValue v=gsai_array_api->array_get(a[0],i);if(v.type!=V_NUMBER)return gsai_array_api->null();gsai_array_api->array_push(&out,gsai_array_nv(fabs(gsai_array_api->number_value(v))));}return out;
}
static GSValue gsai_array_info_fn(GSValue*a,size_t n){
    (void)a;(void)n;GSValue o=gsai_array_api->object();
    gsai_array_api->object_set(&o,"name",gsai_array_api->string("gs_array"));gsai_array_api->object_set(&o,"version",gsai_array_api->string("0.1.0"));
    gsai_array_api->object_set(&o,"storage",gsai_array_api->string("VM nested arrays at API boundary; checked temporary C buffers"));
    gsai_array_api->object_set(&o,"status",gsai_array_api->string("initial CPU numerical foundation; not full NumPy parity"));return o;
}
GSValue gsai_init_array(const GSNativeAPI *native_api){
    gsai_array_api=native_api;GSValue m=gsai_array_api->object();
    gsai_array_api->object_set(&m,"info",gsai_array_api->native(gsai_array_info_fn));gsai_array_api->object_set(&m,"shape",gsai_array_api->native(gsai_array_shape_fn));
    gsai_array_api->object_set(&m,"zeros",gsai_array_api->native(gsai_array_zeros_fn));gsai_array_api->object_set(&m,"ones",gsai_array_api->native(gsai_array_ones_fn));
    gsai_array_api->object_set(&m,"add",gsai_array_api->native(gsai_array_add_fn));gsai_array_api->object_set(&m,"multiply",gsai_array_api->native(gsai_array_multiply_fn));
    gsai_array_api->object_set(&m,"transpose",gsai_array_api->native(gsai_array_transpose_fn));gsai_array_api->object_set(&m,"matmul",gsai_array_api->native(gsai_array_matmul_fn));
    gsai_array_api->object_set(&m,"dot",gsai_array_api->native(gsai_array_dot_fn));gsai_array_api->object_set(&m,"sum",gsai_array_api->native(gsai_array_sum_fn));
    gsai_array_api->object_set(&m,"mean",gsai_array_api->native(gsai_array_mean_fn));gsai_array_api->object_set(&m,"variance",gsai_array_api->native(gsai_array_variance_fn));gsai_array_api->object_set(&m,"std",gsai_array_api->native(gsai_array_std_fn));gsai_array_api->object_set(&m,"abs",gsai_array_api->native(gsai_array_abs_fn));gsai_array_api->object_set(&m,"min",gsai_array_api->native(gsai_array_min_fn));gsai_array_api->object_set(&m,"max",gsai_array_api->native(gsai_array_max_fn));
    return m;
}


/* ===== gs_neural ===== */

/* Initial CPU-only deep-learning foundation: a real trainable linear model.
 * General reverse-mode autograd and neural-network modules are future stages. */
static const GSNativeAPI *gsai_neural_api;
#define gsai_neural_LIMIT ((size_t)1000000)
static int gsai_neural_matrix_dims(GSValue v,size_t*r,size_t*c){
 if(v.type!=V_ARRAY)return 0;*r=gsai_neural_api->array_count(v);*c=0;if(*r>gsai_neural_LIMIT)return 0;if(!*r)return 1;
 GSValue row=gsai_neural_api->array_get(v,0);if(row.type!=V_ARRAY)return 0;*c=gsai_neural_api->array_count(row);if(*c&&*r>gsai_neural_LIMIT/ *c)return 0;
 for(size_t i=0;i<*r;i++){row=gsai_neural_api->array_get(v,i);if(row.type!=V_ARRAY||gsai_neural_api->array_count(row)!=*c)return 0;for(size_t j=0;j<*c;j++)if(gsai_neural_api->array_get(row,j).type!=V_NUMBER)return 0;}return 1;
}
static GSValue gsai_neural_get(GSValue v,size_t i){return gsai_neural_api->array_get(v,i);}
static double gsai_neural_num(GSValue v){return gsai_neural_api->number_value(v);}
static GSValue gsai_neural_model_value(size_t features,const double*w,double b,double loss,size_t epochs){
 GSValue m=gsai_neural_api->object(),weights=gsai_neural_api->array();for(size_t j=0;j<features;j++)gsai_neural_api->array_push(&weights,gsai_neural_api->number(w[j]));
 gsai_neural_api->object_set(&m,"kind",gsai_neural_api->string("linear_regression"));gsai_neural_api->object_set(&m,"weights",weights);
 gsai_neural_api->object_set(&m,"bias",gsai_neural_api->number(b));gsai_neural_api->object_set(&m,"loss",gsai_neural_api->number(loss));gsai_neural_api->object_set(&m,"features",gsai_neural_api->number((double)features));gsai_neural_api->object_set(&m,"epochs",gsai_neural_api->number((double)epochs));gsai_neural_api->object_set(&m,"optimizer",gsai_neural_api->string("batch_gradient_descent"));return m;
}
static GSValue gsai_neural_train_linear(GSValue*a,size_t n){
 size_t rows,cols;if(n<4||!gsai_neural_matrix_dims(a[0],&rows,&cols)||!rows||!cols||a[1].type!=V_ARRAY||gsai_neural_api->array_count(a[1])!=rows||a[2].type!=V_NUMBER||a[3].type!=V_NUMBER)return gsai_neural_api->null();
 double lr=gsai_neural_num(a[2]),epochs_d=gsai_neural_num(a[3]);if(!(lr>0.0)||!isfinite(lr)||epochs_d<1||epochs_d>1000000||floor(epochs_d)!=epochs_d)return gsai_neural_api->null();
 double*w=calloc(cols,sizeof(*w)),*grad=calloc(cols,sizeof(*grad));if(!w||!grad){free(w);free(grad);return gsai_neural_api->null();}
 double bias=0,loss=0;size_t epochs=(size_t)epochs_d;
 for(size_t ep=0;ep<epochs;ep++){
  for(size_t j=0;j<cols;j++)grad[j]=0;double gb=0;loss=0;
  for(size_t i=0;i<rows;i++){
   GSValue row=gsai_neural_get(a[0],i),yv=gsai_neural_get(a[1],i);if(yv.type!=V_NUMBER){free(w);free(grad);return gsai_neural_api->null();}
   double pred=bias;for(size_t j=0;j<cols;j++)pred+=w[j]*gsai_neural_num(gsai_neural_get(row,j));double err=pred-gsai_neural_num(yv);loss+=err*err;gb+=err;
   for(size_t j=0;j<cols;j++)grad[j]+=err*gsai_neural_num(gsai_neural_get(row,j));
  }
  double scale=2.0/(double)rows;loss/=(double)rows;bias-=lr*gb*scale;for(size_t j=0;j<cols;j++)w[j]-=lr*grad[j]*scale;
 }
 GSValue out=gsai_neural_model_value(cols,w,bias,loss,epochs);free(w);free(grad);return out;
}
static GSValue gsai_neural_predict_linear(GSValue*a,size_t n){
 if(n<2||a[0].type!=V_OBJECT)return gsai_neural_api->null();GSValue weights=gsai_neural_api->object_get(a[0],"weights"),biasv=gsai_neural_api->object_get(a[0],"bias");size_t rows,cols;
 if(weights.type!=V_ARRAY||biasv.type!=V_NUMBER||!gsai_neural_matrix_dims(a[1],&rows,&cols)||gsai_neural_api->array_count(weights)!=cols)return gsai_neural_api->null();
 GSValue out=gsai_neural_api->array();for(size_t i=0;i<rows;i++){GSValue row=gsai_neural_get(a[1],i);double p=gsai_neural_num(biasv);for(size_t j=0;j<cols;j++)p+=gsai_neural_num(gsai_neural_get(weights,j))*gsai_neural_num(gsai_neural_get(row,j));gsai_neural_api->array_push(&out,gsai_neural_api->number(p));}return out;
}
static GSValue gsai_neural_mse_fn(GSValue*a,size_t n){
 if(n<2||a[0].type!=V_ARRAY||a[1].type!=V_ARRAY)return gsai_neural_api->null();size_t x=gsai_neural_api->array_count(a[0]),y=gsai_neural_api->array_count(a[1]);if(!x||x!=y)return gsai_neural_api->null();double s=0;
 for(size_t i=0;i<x;i++){GSValue u=gsai_neural_get(a[0],i),v=gsai_neural_get(a[1],i);if(u.type!=V_NUMBER||v.type!=V_NUMBER)return gsai_neural_api->null();double d=gsai_neural_num(u)-gsai_neural_num(v);s+=d*d;}return gsai_neural_api->number(s/(double)x);
}
static GSValue gsai_neural_activation(GSValue*a,size_t n,int sigmoid){
 if(!n)return gsai_neural_api->null();if(a[0].type==V_NUMBER){double x=gsai_neural_num(a[0]);return gsai_neural_api->number(sigmoid?1.0/(1.0+exp(-x)):(x>0?x:0));}
 if(a[0].type!=V_ARRAY)return gsai_neural_api->null();GSValue out=gsai_neural_api->array();size_t count=gsai_neural_api->array_count(a[0]);
 for(size_t i=0;i<count;i++){GSValue v=gsai_neural_get(a[0],i);if(v.type!=V_NUMBER)return gsai_neural_api->null();double x=gsai_neural_num(v);gsai_neural_api->array_push(&out,gsai_neural_api->number(sigmoid?1.0/(1.0+exp(-x)):(x>0?x:0)));}return out;
}
static GSValue gsai_neural_relu_fn(GSValue*a,size_t n){return gsai_neural_activation(a,n,0);}
static GSValue gsai_neural_sigmoid_fn(GSValue*a,size_t n){return gsai_neural_activation(a,n,1);}
static GSValue gsai_neural_softmax_fn(GSValue*a,size_t n){
 if(!n||a[0].type!=V_ARRAY)return gsai_neural_api->null();size_t count=gsai_neural_api->array_count(a[0]);if(!count||count>gsai_neural_LIMIT)return gsai_neural_api->null();
 double maxv=-INFINITY;for(size_t i=0;i<count;i++){GSValue v=gsai_neural_get(a[0],i);if(v.type!=V_NUMBER||!isfinite(gsai_neural_num(v)))return gsai_neural_api->null();if(gsai_neural_num(v)>maxv)maxv=gsai_neural_num(v);}
 double total=0.0,*p=malloc(count*sizeof(*p));if(!p)return gsai_neural_api->null();
 for(size_t i=0;i<count;i++){p[i]=exp(gsai_neural_num(gsai_neural_get(a[0],i))-maxv);total+=p[i];}
 if(!(total>0.0)||!isfinite(total)){free(p);return gsai_neural_api->null();}
 GSValue out=gsai_neural_api->array();for(size_t i=0;i<count;i++)gsai_neural_api->array_push(&out,gsai_neural_api->number(p[i]/total));free(p);return out;
}
static GSValue gsai_neural_mse_grad_fn(GSValue*a,size_t n){
 if(n<2||a[0].type!=V_ARRAY||a[1].type!=V_ARRAY)return gsai_neural_api->null();size_t count=gsai_neural_api->array_count(a[0]);if(!count||count!=gsai_neural_api->array_count(a[1])||count>gsai_neural_LIMIT)return gsai_neural_api->null();
 GSValue out=gsai_neural_api->array();for(size_t i=0;i<count;i++){GSValue p=gsai_neural_get(a[0],i),y=gsai_neural_get(a[1],i);if(p.type!=V_NUMBER||y.type!=V_NUMBER)return gsai_neural_api->null();gsai_neural_api->array_push(&out,gsai_neural_api->number(2.0*(gsai_neural_num(p)-gsai_neural_num(y))/(double)count));}return out;
}
static GSValue gsai_neural_binary_cross_entropy_fn(GSValue*a,size_t n){
 if(n<2||a[0].type!=V_ARRAY||a[1].type!=V_ARRAY)return gsai_neural_api->null();size_t count=gsai_neural_api->array_count(a[0]);if(!count||count!=gsai_neural_api->array_count(a[1])||count>gsai_neural_LIMIT)return gsai_neural_api->null();
 double loss=0.0;const double eps=1e-15;
 for(size_t i=0;i<count;i++){GSValue pv=gsai_neural_get(a[0],i),yv=gsai_neural_get(a[1],i);if(pv.type!=V_NUMBER||yv.type!=V_NUMBER)return gsai_neural_api->null();double p=gsai_neural_num(pv),y=gsai_neural_num(yv);if(!isfinite(p)||!isfinite(y)||p<0.0||p>1.0||(y!=0.0&&y!=1.0))return gsai_neural_api->null();if(p<eps)p=eps;if(p>1.0-eps)p=1.0-eps;loss-=y*log(p)+(1.0-y)*log(1.0-p);}
 return gsai_neural_api->number(loss/(double)count);
}
static GSValue gsai_neural_dense_fn(GSValue*a,size_t n){
 size_t rows,features,wr,units;if(n<3||!gsai_neural_matrix_dims(a[0],&rows,&features)||!gsai_neural_matrix_dims(a[1],&wr,&units)||features!=wr||a[2].type!=V_ARRAY||gsai_neural_api->array_count(a[2])!=units||!rows||!features||!units)return gsai_neural_api->null();
 GSValue out=gsai_neural_api->array();for(size_t i=0;i<rows;i++){GSValue xrow=gsai_neural_get(a[0],i),outrow=gsai_neural_api->array();for(size_t u=0;u<units;u++){GSValue bv=gsai_neural_get(a[2],u);if(bv.type!=V_NUMBER)return gsai_neural_api->null();double value=gsai_neural_num(bv);for(size_t j=0;j<features;j++)value+=gsai_neural_num(gsai_neural_get(xrow,j))*gsai_neural_num(gsai_neural_get(gsai_neural_get(a[1],j),u));if(!isfinite(value))return gsai_neural_api->null();gsai_neural_api->array_push(&outrow,gsai_neural_api->number(value));}gsai_neural_api->array_push(&out,outrow);}return out;
}
static GSValue gsai_neural_nested_matrix(const double*p,size_t rows,size_t cols){
 GSValue out=gsai_neural_api->array();for(size_t i=0;i<rows;i++){GSValue row=gsai_neural_api->array();for(size_t j=0;j<cols;j++)gsai_neural_api->array_push(&row,gsai_neural_api->number(p[i*cols+j]));gsai_neural_api->array_push(&out,row);}return out;
}
static GSValue gsai_neural_vector_value(const double*p,size_t count){GSValue out=gsai_neural_api->array();for(size_t i=0;i<count;i++)gsai_neural_api->array_push(&out,gsai_neural_api->number(p[i]));return out;}
static GSValue gsai_neural_train_mlp_fn(GSValue*a,size_t n){
 size_t rows,features;if(n<5||!gsai_neural_matrix_dims(a[0],&rows,&features)||!rows||!features||a[1].type!=V_ARRAY||gsai_neural_api->array_count(a[1])!=rows||a[2].type!=V_NUMBER||a[3].type!=V_NUMBER||a[4].type!=V_NUMBER)return gsai_neural_api->null();
 double hd=gsai_neural_num(a[2]),ed=gsai_neural_num(a[3]),lr=gsai_neural_num(a[4]);if(hd<1||hd>4096||floor(hd)!=hd||ed<1||ed>100000||floor(ed)!=ed||!(lr>0)||!isfinite(lr)||rows>gsai_neural_LIMIT/features)return gsai_neural_api->null();
 size_t hidden=(size_t)hd,epochs=(size_t)ed;if(features>gsai_neural_LIMIT/hidden||rows>gsai_neural_LIMIT/hidden)return gsai_neural_api->null();
 for(size_t i=0;i<rows;i++){GSValue y=gsai_neural_get(a[1],i);if(y.type!=V_NUMBER||!isfinite(gsai_neural_num(y)))return gsai_neural_api->null();}
 double *X=malloc(rows*features*sizeof(double)),*w1=calloc(features*hidden,sizeof(double)),*b1=calloc(hidden,sizeof(double)),*w2=calloc(hidden,sizeof(double)),*b2=calloc(1,sizeof(double));
 double *gw1=calloc(features*hidden,sizeof(double)),*gb1=calloc(hidden,sizeof(double)),*gw2=calloc(hidden,sizeof(double)),*gb2=calloc(1,sizeof(double)),*h=malloc(rows*hidden*sizeof(double));
 if(!X||!w1||!b1||!w2||!b2||!gw1||!gb1||!gw2||!gb2||!h){free(X);free(w1);free(b1);free(w2);free(b2);free(gw1);free(gb1);free(gw2);free(gb2);free(h);return gsai_neural_api->null();}
 for(size_t i=0;i<rows;i++)for(size_t j=0;j<features;j++)X[i*features+j]=gsai_neural_num(gsai_neural_get(gsai_neural_get(a[0],i),j));
 for(size_t i=0;i<features*hidden;i++)w1[i]=0.05*sin((double)(i+1)*1.6180339887498948);
 for(size_t j=0;j<hidden;j++)w2[j]=0.05*cos((double)(j+1)*0.7548776662466927);
 double loss=0.0;
 for(size_t epoch=0;epoch<epochs;epoch++){
  memset(gw1,0,features*hidden*sizeof(double));memset(gb1,0,hidden*sizeof(double));memset(gw2,0,hidden*sizeof(double));gb2[0]=0;loss=0;
  for(size_t i=0;i<rows;i++){
   double pred=b2[0];for(size_t j=0;j<hidden;j++){double z=b1[j];for(size_t k=0;k<features;k++)z+=X[i*features+k]*w1[k*hidden+j];h[i*hidden+j]=z>0?z:0;pred+=h[i*hidden+j]*w2[j];}
   double err=pred-gsai_neural_num(gsai_neural_get(a[1],i));loss+=err*err;double delta=2.0*err/(double)rows;gb2[0]+=delta;
   for(size_t j=0;j<hidden;j++){gw2[j]+=delta*h[i*hidden+j];double dh=delta*w2[j];if(h[i*hidden+j]<=0)dh=0;gb1[j]+=dh;for(size_t k=0;k<features;k++)gw1[k*hidden+j]+=dh*X[i*features+k];}
  }
  loss/=(double)rows;if(!isfinite(loss)){loss=INFINITY;break;}
  for(size_t i=0;i<features*hidden;i++)w1[i]-=lr*gw1[i];for(size_t j=0;j<hidden;j++){b1[j]-=lr*gb1[j];w2[j]-=lr*gw2[j];}b2[0]-=lr*gb2[0];
 }
 GSValue model=gsai_neural_api->null();if(isfinite(loss)){model=gsai_neural_api->object();gsai_neural_api->object_set(&model,"kind",gsai_neural_api->string("dense_relu_regression"));gsai_neural_api->object_set(&model,"features",gsai_neural_api->number((double)features));gsai_neural_api->object_set(&model,"hidden",gsai_neural_api->number((double)hidden));gsai_neural_api->object_set(&model,"epochs",gsai_neural_api->number((double)epochs));gsai_neural_api->object_set(&model,"learning_rate",gsai_neural_api->number(lr));gsai_neural_api->object_set(&model,"loss",gsai_neural_api->number(loss));gsai_neural_api->object_set(&model,"weights1",gsai_neural_nested_matrix(w1,features,hidden));gsai_neural_api->object_set(&model,"bias1",gsai_neural_vector_value(b1,hidden));gsai_neural_api->object_set(&model,"weights2",gsai_neural_vector_value(w2,hidden));gsai_neural_api->object_set(&model,"bias2",gsai_neural_api->number(b2[0]));}
 free(X);free(w1);free(b1);free(w2);free(b2);free(gw1);free(gb1);free(gw2);free(gb2);free(h);return model;
}
static GSValue gsai_neural_predict_mlp_fn(GSValue*a,size_t n){
 size_t rows,features,wr,hidden;if(n<2||!gsai_neural_matrix_dims(a[0],&rows,&features)||a[1].type!=V_OBJECT)return gsai_neural_api->null();
 GSValue fv=gsai_neural_api->object_get(a[1],"features"),hv=gsai_neural_api->object_get(a[1],"hidden"),w1=gsai_neural_api->object_get(a[1],"weights1"),b1=gsai_neural_api->object_get(a[1],"bias1"),w2=gsai_neural_api->object_get(a[1],"weights2"),b2=gsai_neural_api->object_get(a[1],"bias2");
 if(fv.type!=V_NUMBER||hv.type!=V_NUMBER||b2.type!=V_NUMBER||fv.as.number!=(double)features||hv.as.number<1||floor(hv.as.number)!=hv.as.number)return gsai_neural_api->null();
 if(!gsai_neural_matrix_dims(w1,&wr,&hidden)||wr!=features||hidden!=(size_t)hv.as.number||b1.type!=V_ARRAY||w2.type!=V_ARRAY||gsai_neural_api->array_count(b1)!=hidden||gsai_neural_api->array_count(w2)!=hidden)return gsai_neural_api->null();
 GSValue out=gsai_neural_api->array();for(size_t i=0;i<rows;i++){double pred=gsai_neural_num(b2);for(size_t j=0;j<hidden;j++){GSValue bj=gsai_neural_get(b1,j),wj=gsai_neural_get(w2,j);if(bj.type!=V_NUMBER||wj.type!=V_NUMBER)return gsai_neural_api->null();double z=gsai_neural_num(bj);for(size_t k=0;k<features;k++)z+=gsai_neural_num(gsai_neural_get(gsai_neural_get(a[0],i),k))*gsai_neural_num(gsai_neural_get(gsai_neural_get(w1,k),j));if(z>0)pred+=z*gsai_neural_num(wj);}if(!isfinite(pred))return gsai_neural_api->null();gsai_neural_api->array_push(&out,gsai_neural_api->number(pred));}return out;
}
static GSValue gsai_neural_info_fn(GSValue*a,size_t n){(void)a;(void)n;GSValue o=gsai_neural_api->object();gsai_neural_api->object_set(&o,"name",gsai_neural_api->string("gs_neural"));gsai_neural_api->object_set(&o,"version",gsai_neural_api->string("0.1.0"));gsai_neural_api->object_set(&o,"backend",gsai_neural_api->string("CPU"));gsai_neural_api->object_set(&o,"status",gsai_neural_api->string("CPU linear regression and one-hidden-layer ReLU regression training; general tensor autograd is provided by gs_autograd"));return o;}
GSValue gsai_init_neural(const GSNativeAPI*native_api){gsai_neural_api=native_api;GSValue m=gsai_neural_api->object();gsai_neural_api->object_set(&m,"info",gsai_neural_api->native(gsai_neural_info_fn));gsai_neural_api->object_set(&m,"gsai_neural_train_linear",gsai_neural_api->native(gsai_neural_train_linear));gsai_neural_api->object_set(&m,"gsai_neural_predict_linear",gsai_neural_api->native(gsai_neural_predict_linear));gsai_neural_api->object_set(&m,"mse",gsai_neural_api->native(gsai_neural_mse_fn));gsai_neural_api->object_set(&m,"relu",gsai_neural_api->native(gsai_neural_relu_fn));gsai_neural_api->object_set(&m,"sigmoid",gsai_neural_api->native(gsai_neural_sigmoid_fn));gsai_neural_api->object_set(&m,"softmax",gsai_neural_api->native(gsai_neural_softmax_fn));gsai_neural_api->object_set(&m,"mse_grad",gsai_neural_api->native(gsai_neural_mse_grad_fn));gsai_neural_api->object_set(&m,"binary_cross_entropy",gsai_neural_api->native(gsai_neural_binary_cross_entropy_fn));gsai_neural_api->object_set(&m,"dense",gsai_neural_api->native(gsai_neural_dense_fn));gsai_neural_api->object_set(&m,"train_mlp",gsai_neural_api->native(gsai_neural_train_mlp_fn));gsai_neural_api->object_set(&m,"predict_mlp",gsai_neural_api->native(gsai_neural_predict_mlp_fn));return m;}


/* ===== gs_optimizer ===== */

/* Stateless optimizer kernels. Adam moments are returned to the caller so
 * checkpoints and reproducibility remain explicit instead of hidden globals. */
static const GSNativeAPI *gsai_optimizer_api;
#define gsai_optimizer_LIMIT ((size_t)1000000)
static int gsai_optimizer_vector(GSValue v,size_t *n,double **out){
    if(v.type!=V_ARRAY)return 0;
    *n=gsai_optimizer_api->array_count(v);if(!*n||*n>gsai_optimizer_LIMIT)return 0;
    double *p=malloc(*n*sizeof(*p));if(!p)return 0;
    for(size_t i=0;i<*n;i++){GSValue x=gsai_optimizer_api->array_get(v,i);if(x.type!=V_NUMBER){free(p);return 0;}p[i]=gsai_optimizer_api->number_value(x);if(!isfinite(p[i])){free(p);return 0;}}
    *out=p;return 1;
}
static GSValue gsai_optimizer_make_vector(const double*p,size_t n){GSValue out=gsai_optimizer_api->array();for(size_t i=0;i<n;i++)gsai_optimizer_api->array_push(&out,gsai_optimizer_api->number(p[i]));return out;}
static GSValue gsai_optimizer_sgd_fn(GSValue*a,size_t n){
    size_t pn,gn;double *p=NULL,*g=NULL;
    if(n<3||a[2].type!=V_NUMBER||!gsai_optimizer_vector(a[0],&pn,&p)||!gsai_optimizer_vector(a[1],&gn,&g)||pn!=gn){free(p);free(g);return gsai_optimizer_api->null();}
    double lr=gsai_optimizer_api->number_value(a[2]);if(!(lr>0)||!isfinite(lr)){free(p);free(g);return gsai_optimizer_api->null();}
    for(size_t i=0;i<pn;i++){p[i]-=lr*g[i];if(!isfinite(p[i])){free(p);free(g);return gsai_optimizer_api->null();}}
    GSValue out=gsai_optimizer_make_vector(p,pn);free(p);free(g);return out;
}
static GSValue gsai_optimizer_clip_fn(GSValue*a,size_t n){
    size_t count;double*p=NULL;if(n<2||a[1].type!=V_NUMBER||!gsai_optimizer_vector(a[0],&count,&p))return gsai_optimizer_api->null();
    double limit=gsai_optimizer_api->number_value(a[1]);if(!(limit>0)||!isfinite(limit)){free(p);return gsai_optimizer_api->null();}
    double norm=0;for(size_t i=0;i<count;i++)norm+=p[i]*p[i];norm=sqrt(norm);
    if(!isfinite(norm)){free(p);return gsai_optimizer_api->null();}
    if(norm>limit){double scale=limit/norm;for(size_t i=0;i<count;i++)p[i]*=scale;}
    GSValue out=gsai_optimizer_api->object();gsai_optimizer_api->object_set(&out,"gradients",gsai_optimizer_make_vector(p,count));gsai_optimizer_api->object_set(&out,"norm",gsai_optimizer_api->number(norm));gsai_optimizer_api->object_set(&out,"clipped",gsai_optimizer_api->boolean(norm>limit));free(p);return out;
}
static GSValue gsai_optimizer_adam_fn(GSValue*a,size_t n){
    if(n<9)return gsai_optimizer_api->null();
    size_t pn,gn,mn,vn;double *p=NULL,*g=NULL,*m=NULL,*v=NULL;
    if(a[2].type!=V_ARRAY||a[3].type!=V_ARRAY||a[4].type!=V_NUMBER||a[5].type!=V_NUMBER||a[6].type!=V_NUMBER||a[7].type!=V_NUMBER||a[8].type!=V_NUMBER||
       !gsai_optimizer_vector(a[0],&pn,&p)||!gsai_optimizer_vector(a[1],&gn,&g)||!gsai_optimizer_vector(a[2],&mn,&m)||!gsai_optimizer_vector(a[3],&vn,&v)||pn!=gn||pn!=mn||pn!=vn){free(p);free(g);free(m);free(v);return gsai_optimizer_api->null();}
    double stepd=gsai_optimizer_api->number_value(a[4]),lr=gsai_optimizer_api->number_value(a[5]),b1=gsai_optimizer_api->number_value(a[6]),b2=gsai_optimizer_api->number_value(a[7]),eps=gsai_optimizer_api->number_value(a[8]);
    if(stepd<1||stepd>1e9||floor(stepd)!=stepd||!(lr>0)||b1<0||b1>=1||b2<0||b2>=1||!(eps>0)||!isfinite(lr)||!isfinite(b1)||!isfinite(b2)||!isfinite(eps)){free(p);free(g);free(m);free(v);return gsai_optimizer_api->null();}
    double c1=1.0-pow(b1,stepd),c2=1.0-pow(b2,stepd);
    for(size_t i=0;i<pn;i++){m[i]=b1*m[i]+(1-b1)*g[i];v[i]=b2*v[i]+(1-b2)*g[i]*g[i];p[i]-=lr*(m[i]/c1)/(sqrt(v[i]/c2)+eps);if(!isfinite(p[i])||!isfinite(m[i])||!isfinite(v[i])){free(p);free(g);free(m);free(v);return gsai_optimizer_api->null();}}
    GSValue out=gsai_optimizer_api->object();gsai_optimizer_api->object_set(&out,"parameters",gsai_optimizer_make_vector(p,pn));gsai_optimizer_api->object_set(&out,"m",gsai_optimizer_make_vector(m,pn));gsai_optimizer_api->object_set(&out,"v",gsai_optimizer_make_vector(v,pn));gsai_optimizer_api->object_set(&out,"step",gsai_optimizer_api->number(stepd));free(p);free(g);free(m);free(v);return out;
}
static GSValue gsai_optimizer_momentum_fn(GSValue*a,size_t n){
    size_t pn,gn,vn;double *p=NULL,*g=NULL,*v=NULL;
    if(n<5||a[3].type!=V_NUMBER||a[4].type!=V_NUMBER||!gsai_optimizer_vector(a[0],&pn,&p)||!gsai_optimizer_vector(a[1],&gn,&g)||!gsai_optimizer_vector(a[2],&vn,&v)||pn!=gn||pn!=vn){free(p);free(g);free(v);return gsai_optimizer_api->null();}
    double lr=gsai_optimizer_api->number_value(a[3]),momentum=gsai_optimizer_api->number_value(a[4]);
    if(!(lr>0.0)||!isfinite(lr)||momentum<0.0||momentum>=1.0||!isfinite(momentum)){free(p);free(g);free(v);return gsai_optimizer_api->null();}
    for(size_t i=0;i<pn;i++){v[i]=momentum*v[i]+g[i];p[i]-=lr*v[i];if(!isfinite(v[i])||!isfinite(p[i])){free(p);free(g);free(v);return gsai_optimizer_api->null();}}
    GSValue out=gsai_optimizer_api->object();gsai_optimizer_api->object_set(&out,"parameters",gsai_optimizer_make_vector(p,pn));gsai_optimizer_api->object_set(&out,"velocity",gsai_optimizer_make_vector(v,pn));free(p);free(g);free(v);return out;
}
static GSValue gsai_optimizer_info_fn(GSValue*a,size_t n){(void)a;(void)n;GSValue o=gsai_optimizer_api->object();gsai_optimizer_api->object_set(&o,"name",gsai_optimizer_api->string("gs_optimizer"));gsai_optimizer_api->object_set(&o,"version",gsai_optimizer_api->string("0.1.0"));gsai_optimizer_api->object_set(&o,"status",gsai_optimizer_api->string("stateless SGD, global-norm clipping, and Adam update kernels"));gsai_optimizer_api->object_set(&o,"backend",gsai_optimizer_api->string("CPU"));return o;}
GSValue gsai_init_optimizer(const GSNativeAPI*native_api){gsai_optimizer_api=native_api;GSValue m=gsai_optimizer_api->object();gsai_optimizer_api->object_set(&m,"info",gsai_optimizer_api->native(gsai_optimizer_info_fn));gsai_optimizer_api->object_set(&m,"sgd",gsai_optimizer_api->native(gsai_optimizer_sgd_fn));gsai_optimizer_api->object_set(&m,"clip_grad_norm",gsai_optimizer_api->native(gsai_optimizer_clip_fn));gsai_optimizer_api->object_set(&m,"adam",gsai_optimizer_api->native(gsai_optimizer_adam_fn));gsai_optimizer_api->object_set(&m,"momentum",gsai_optimizer_api->native(gsai_optimizer_momentum_fn));return m;}


/* ===== gs_dataset ===== */

/* Small checked dataset utilities. Inputs and outputs use ordinary VM arrays,
 * keeping the native module ABI independent of the greenServeFE VM internals. */
static const GSNativeAPI *gsai_dataset_api;
#define gsai_dataset_ROW_LIMIT ((size_t)1000000)
static uint64_t rng_state=UINT64_C(0x9e3779b97f4a7c15);
static uint64_t gsai_dataset_next_random(void){rng_state^=rng_state<<13;rng_state^=rng_state>>7;rng_state^=rng_state<<17;return rng_state;}
static GSValue gsai_dataset_copy_rows(GSValue x,const size_t*idx,size_t begin,size_t end){GSValue out=gsai_dataset_api->array();for(size_t i=begin;i<end;i++)gsai_dataset_api->array_push(&out,gsai_dataset_api->copy(gsai_dataset_api->array_get(x,idx[i])));return out;}
static int gsai_dataset_valid_pair(GSValue x,GSValue y,size_t *rows){if(x.type!=V_ARRAY||y.type!=V_ARRAY)return 0;*rows=gsai_dataset_api->array_count(x);return *rows>0&&*rows<=gsai_dataset_ROW_LIMIT&&gsai_dataset_api->array_count(y)==*rows;}
static GSValue gsai_dataset_shuffle_fn(GSValue*a,size_t n){
 size_t rows;if(n<2||!gsai_dataset_valid_pair(a[0],a[1],&rows))return gsai_dataset_api->null();
 if(n>2&&a[2].type==V_NUMBER)rng_state=(uint64_t)gsai_dataset_api->number_value(a[2]);if(!rng_state)rng_state=1;
 size_t *idx=malloc(rows*sizeof(*idx));if(!idx)return gsai_dataset_api->null();for(size_t i=0;i<rows;i++)idx[i]=i;
 for(size_t i=rows;i>1;i--){size_t j=(size_t)(gsai_dataset_next_random()%(uint64_t)i),t=idx[i-1];idx[i-1]=idx[j];idx[j]=t;}
 GSValue out=gsai_dataset_api->object();gsai_dataset_api->object_set(&out,"X",gsai_dataset_copy_rows(a[0],idx,0,rows));gsai_dataset_api->object_set(&out,"y",gsai_dataset_copy_rows(a[1],idx,0,rows));gsai_dataset_api->object_set(&out,"rows",gsai_dataset_api->number((double)rows));free(idx);return out;
}
static GSValue gsai_dataset_batches_fn(GSValue*a,size_t n){
 size_t rows;if(n<3||!gsai_dataset_valid_pair(a[0],a[1],&rows)||a[2].type!=V_NUMBER)return gsai_dataset_api->null();
 double bd=gsai_dataset_api->number_value(a[2]);if(bd<1||bd>(double)rows||floor(bd)!=bd)return gsai_dataset_api->null();size_t batch=(size_t)bd;int drop=n>3&&gsai_dataset_api->truthy(a[3]);
 GSValue out=gsai_dataset_api->array();for(size_t start=0;start<rows;start+=batch){size_t end=start+batch;if(end>rows){if(drop)break;end=rows;}GSValue item=gsai_dataset_api->object();GSValue xs=gsai_dataset_api->array(),ys=gsai_dataset_api->array();for(size_t i=start;i<end;i++){gsai_dataset_api->array_push(&xs,gsai_dataset_api->copy(gsai_dataset_api->array_get(a[0],i)));gsai_dataset_api->array_push(&ys,gsai_dataset_api->copy(gsai_dataset_api->array_get(a[1],i)));}gsai_dataset_api->object_set(&item,"X",xs);gsai_dataset_api->object_set(&item,"y",ys);gsai_dataset_api->object_set(&item,"size",gsai_dataset_api->number((double)(end-start)));gsai_dataset_api->array_push(&out,item);}
 return out;
}
static GSValue gsai_dataset_one_hot_fn(GSValue*a,size_t n){
 if(n<2||a[0].type!=V_ARRAY||a[1].type!=V_NUMBER)return gsai_dataset_api->null();size_t rows=gsai_dataset_api->array_count(a[0]);double cd=gsai_dataset_api->number_value(a[1]);if(!rows||rows>gsai_dataset_ROW_LIMIT||cd<1||cd>100000||floor(cd)!=cd)return gsai_dataset_api->null();size_t classes=(size_t)cd;if(rows>gsai_dataset_ROW_LIMIT/classes)return gsai_dataset_api->null();
 GSValue out=gsai_dataset_api->array();for(size_t i=0;i<rows;i++){GSValue v=gsai_dataset_api->array_get(a[0],i);if(v.type!=V_NUMBER)return gsai_dataset_api->null();double d=gsai_dataset_api->number_value(v);if(d<0||d>=(double)classes||floor(d)!=d)return gsai_dataset_api->null();size_t label=(size_t)d;GSValue row=gsai_dataset_api->array();for(size_t j=0;j<classes;j++)gsai_dataset_api->array_push(&row,gsai_dataset_api->number(j==label?1.0:0.0));gsai_dataset_api->array_push(&out,row);}return out;
}
static GSValue gsai_dataset_split_fn(GSValue*a,size_t n){
    size_t rows;if(n<3||!gsai_dataset_valid_pair(a[0],a[1],&rows)||rows<2||a[2].type!=V_NUMBER)return gsai_dataset_api->null();
    double fraction=gsai_dataset_api->number_value(a[2]);if(!isfinite(fraction)||fraction<=0.0||fraction>=1.0)return gsai_dataset_api->null();
    if(n>3&&a[3].type==V_NUMBER){double seed=gsai_dataset_api->number_value(a[3]);if(!isfinite(seed)||seed<0.0||seed>9007199254740991.0||floor(seed)!=seed)return gsai_dataset_api->null();rng_state=(uint64_t)seed;}
    if(!rng_state)rng_state=1;size_t test=(size_t)floor((double)rows*fraction);if(!test)test=1;if(test>=rows)test=rows-1;
    size_t *idx=malloc(rows*sizeof(*idx));if(!idx)return gsai_dataset_api->null();for(size_t i=0;i<rows;i++)idx[i]=i;
    for(size_t i=rows;i>1;i--){size_t j=(size_t)(gsai_dataset_next_random()%(uint64_t)i),t=idx[i-1];idx[i-1]=idx[j];idx[j]=t;}
    GSValue out=gsai_dataset_api->object();gsai_dataset_api->object_set(&out,"X_train",gsai_dataset_copy_rows(a[0],idx,0,rows-test));gsai_dataset_api->object_set(&out,"y_train",gsai_dataset_copy_rows(a[1],idx,0,rows-test));gsai_dataset_api->object_set(&out,"X_test",gsai_dataset_copy_rows(a[0],idx,rows-test,rows));gsai_dataset_api->object_set(&out,"y_test",gsai_dataset_copy_rows(a[1],idx,rows-test,rows));gsai_dataset_api->object_set(&out,"test_rows",gsai_dataset_api->number((double)test));free(idx);return out;
}
static GSValue gsai_dataset_info_fn(GSValue*a,size_t n){(void)a;(void)n;GSValue o=gsai_dataset_api->object();gsai_dataset_api->object_set(&o,"name",gsai_dataset_api->string("gs_dataset"));gsai_dataset_api->object_set(&o,"version",gsai_dataset_api->string("0.1.0"));gsai_dataset_api->object_set(&o,"status",gsai_dataset_api->string("paired dataset shuffle, mini-batches, and one-hot labels"));return o;}
GSValue gsai_init_dataset(const GSNativeAPI*native_api){gsai_dataset_api=native_api;GSValue m=gsai_dataset_api->object();gsai_dataset_api->object_set(&m,"info",gsai_dataset_api->native(gsai_dataset_info_fn));gsai_dataset_api->object_set(&m,"shuffle",gsai_dataset_api->native(gsai_dataset_shuffle_fn));gsai_dataset_api->object_set(&m,"batches",gsai_dataset_api->native(gsai_dataset_batches_fn));gsai_dataset_api->object_set(&m,"one_hot",gsai_dataset_api->native(gsai_dataset_one_hot_fn));gsai_dataset_api->object_set(&m,"train_test_split",gsai_dataset_api->native(gsai_dataset_split_fn));return m;}


/* ===== gs_learn ===== */

/* Initial classical-ML slice: deterministic split, scaling and evaluation
 * metrics. Estimators and cross-validation are planned follow-on milestones. */
static const GSNativeAPI *gsai_learn_api;
#define gsai_learn_LIMIT ((size_t)1000000)
static uint64_t rng=UINT64_C(0x6a09e667f3bcc909);
static uint64_t gsai_learn_next_random(void){rng^=rng<<13;rng^=rng>>7;rng^=rng<<17;return rng;}
static int gsai_learn_dims(GSValue v,size_t*r,size_t*c){
 if(v.type!=V_ARRAY)return 0;*r=gsai_learn_api->array_count(v);*c=0;if(*r>gsai_learn_LIMIT)return 0;if(!*r)return 1;GSValue row=gsai_learn_api->array_get(v,0);if(row.type!=V_ARRAY)return 0;*c=gsai_learn_api->array_count(row);if(*c&&*r>gsai_learn_LIMIT/ *c)return 0;
 for(size_t i=0;i<*r;i++){row=gsai_learn_api->array_get(v,i);if(row.type!=V_ARRAY||gsai_learn_api->array_count(row)!=*c)return 0;for(size_t j=0;j<*c;j++)if(gsai_learn_api->array_get(row,j).type!=V_NUMBER)return 0;}return 1;
}
static double gsai_learn_val(GSValue v){return gsai_learn_api->number_value(v);}
static GSValue gsai_learn_split_fn(GSValue*a,size_t n){
 size_t rows,cols;if(n<3||!gsai_learn_dims(a[0],&rows,&cols)||!rows||a[1].type!=V_ARRAY||gsai_learn_api->array_count(a[1])!=rows||a[2].type!=V_NUMBER)return gsai_learn_api->null();
 double frac=gsai_learn_val(a[2]);if(!(frac>0&&frac<1))return gsai_learn_api->null();size_t test=(size_t)floor((double)rows*frac);if(!test)test=1;if(test>=rows)test=rows-1;
 size_t *idx=malloc(rows*sizeof(*idx));if(!idx)return gsai_learn_api->null();for(size_t i=0;i<rows;i++)idx[i]=i;
 if(n>3&&a[3].type==V_NUMBER)rng=(uint64_t)gsai_learn_val(a[3]);if(!rng)rng=UINT64_C(1);
 for(size_t i=rows;i>1;i--){size_t j=(size_t)(gsai_learn_next_random()%(uint64_t)i);size_t t=idx[i-1];idx[i-1]=idx[j];idx[j]=t;}
 GSValue xt=gsai_learn_api->array(),xv=gsai_learn_api->array(),yt=gsai_learn_api->array(),yv=gsai_learn_api->array();
 for(size_t k=0;k<rows;k++){size_t i=idx[k];if(k<rows-test){gsai_learn_api->array_push(&xt,gsai_learn_api->copy(gsai_learn_api->array_get(a[0],i)));gsai_learn_api->array_push(&yt,gsai_learn_api->copy(gsai_learn_api->array_get(a[1],i)));}else{gsai_learn_api->array_push(&xv,gsai_learn_api->copy(gsai_learn_api->array_get(a[0],i)));gsai_learn_api->array_push(&yv,gsai_learn_api->copy(gsai_learn_api->array_get(a[1],i)));}}
 free(idx);GSValue out=gsai_learn_api->object();gsai_learn_api->object_set(&out,"X_train",xt);gsai_learn_api->object_set(&out,"X_test",xv);gsai_learn_api->object_set(&out,"y_train",yt);gsai_learn_api->object_set(&out,"y_test",yv);return out;
}
static GSValue gsai_learn_standardize_fn(GSValue*a,size_t n){
 size_t r,c;if(!n||!gsai_learn_dims(a[0],&r,&c)||!r||!c)return gsai_learn_api->null();double*mean=calloc(c,sizeof(*mean)),*sd=calloc(c,sizeof(*sd));if(!mean||!sd){free(mean);free(sd);return gsai_learn_api->null();}
 for(size_t i=0;i<r;i++)for(size_t j=0;j<c;j++)mean[j]+=gsai_learn_val(gsai_learn_api->array_get(gsai_learn_api->array_get(a[0],i),j));
 for(size_t j=0;j<c;j++)mean[j]/=(double)r;
 for(size_t i=0;i<r;i++)for(size_t j=0;j<c;j++){double d=gsai_learn_val(gsai_learn_api->array_get(gsai_learn_api->array_get(a[0],i),j))-mean[j];sd[j]+=d*d;}
 for(size_t j=0;j<c;j++){sd[j]=sqrt(sd[j]/(double)r);if(sd[j]==0)sd[j]=1;}
 GSValue outdata=gsai_learn_api->array(),means=gsai_learn_api->array(),stds=gsai_learn_api->array();
 for(size_t j=0;j<c;j++){gsai_learn_api->array_push(&means,gsai_learn_api->number(mean[j]));gsai_learn_api->array_push(&stds,gsai_learn_api->number(sd[j]));}
 for(size_t i=0;i<r;i++){GSValue row=gsai_learn_api->array();for(size_t j=0;j<c;j++){double x=gsai_learn_val(gsai_learn_api->array_get(gsai_learn_api->array_get(a[0],i),j));gsai_learn_api->array_push(&row,gsai_learn_api->number((x-mean[j])/sd[j]));}gsai_learn_api->array_push(&outdata,row);}
 free(mean);free(sd);GSValue out=gsai_learn_api->object();gsai_learn_api->object_set(&out,"data",outdata);gsai_learn_api->object_set(&out,"mean",means);gsai_learn_api->object_set(&out,"scale",stds);return out;
}
static GSValue gsai_learn_mse_fn(GSValue*a,size_t n){
 if(n<2||a[0].type!=V_ARRAY||a[1].type!=V_ARRAY)return gsai_learn_api->null();size_t x=gsai_learn_api->array_count(a[0]);if(!x||gsai_learn_api->array_count(a[1])!=x)return gsai_learn_api->null();double s=0;
 for(size_t i=0;i<x;i++){GSValue u=gsai_learn_api->array_get(a[0],i),v=gsai_learn_api->array_get(a[1],i);if(u.type!=V_NUMBER||v.type!=V_NUMBER)return gsai_learn_api->null();double d=gsai_learn_val(u)-gsai_learn_val(v);s+=d*d;}return gsai_learn_api->number(s/(double)x);
}
static GSValue gsai_learn_accuracy_fn(GSValue*a,size_t n){
 if(n<2||a[0].type!=V_ARRAY||a[1].type!=V_ARRAY)return gsai_learn_api->null();size_t x=gsai_learn_api->array_count(a[0]);if(!x||gsai_learn_api->array_count(a[1])!=x)return gsai_learn_api->null();size_t correct=0;
 for(size_t i=0;i<x;i++)if(gsai_learn_api->array_get(a[0],i).type==gsai_learn_api->array_get(a[1],i).type){GSValue u=gsai_learn_api->array_get(a[0],i),v=gsai_learn_api->array_get(a[1],i);if(u.type==V_NUMBER&&v.type==V_NUMBER){if(gsai_learn_val(u)==gsai_learn_val(v))correct++;}else if(u.type==V_STRING&&v.type==V_STRING){const char*us=gsai_learn_api->cstring(u),*vs=gsai_learn_api->cstring(v);if(us&&vs&&*us==*vs){size_t k=0;while(us[k]&&us[k]==vs[k])k++;if(!us[k]&&!vs[k])correct++;}}else if(u.type==V_BOOL&&v.type==V_BOOL&&u.as.boolean==v.as.boolean)correct++;}
 return gsai_learn_api->number((double)correct/(double)x);
}
static int gsai_learn_numeric_pair(GSValue*a,size_t n,size_t*count){
 if(n<2||a[0].type!=V_ARRAY||a[1].type!=V_ARRAY)return 0;*count=gsai_learn_api->array_count(a[0]);if(!*count||*count!=gsai_learn_api->array_count(a[1])||*count>gsai_learn_LIMIT)return 0;
 for(size_t i=0;i<*count;i++){GSValue x=gsai_learn_api->array_get(a[0],i),y=gsai_learn_api->array_get(a[1],i);if(x.type!=V_NUMBER||y.type!=V_NUMBER||!isfinite(gsai_learn_val(x))||!isfinite(gsai_learn_val(y)))return 0;}return 1;
}
static GSValue gsai_learn_mae_fn(GSValue*a,size_t n){size_t count;if(!gsai_learn_numeric_pair(a,n,&count))return gsai_learn_api->null();double s=0.0;for(size_t i=0;i<count;i++)s+=fabs(gsai_learn_val(gsai_learn_api->array_get(a[0],i))-gsai_learn_val(gsai_learn_api->array_get(a[1],i)));return gsai_learn_api->number(s/(double)count);}
static GSValue gsai_learn_rmse_fn(GSValue*a,size_t n){size_t count;if(!gsai_learn_numeric_pair(a,n,&count))return gsai_learn_api->null();double s=0.0;for(size_t i=0;i<count;i++){double d=gsai_learn_val(gsai_learn_api->array_get(a[0],i))-gsai_learn_val(gsai_learn_api->array_get(a[1],i));s+=d*d;}return gsai_learn_api->number(sqrt(s/(double)count));}
static GSValue gsai_learn_r2_fn(GSValue*a,size_t n){size_t count;if(!gsai_learn_numeric_pair(a,n,&count))return gsai_learn_api->null();double mean=0.0,res=0.0,total=0.0;for(size_t i=0;i<count;i++)mean+=gsai_learn_val(gsai_learn_api->array_get(a[0],i));mean/=(double)count;for(size_t i=0;i<count;i++){double y=gsai_learn_val(gsai_learn_api->array_get(a[0],i)),p=gsai_learn_val(gsai_learn_api->array_get(a[1],i)),d=y-p;res+=d*d;d=y-mean;total+=d*d;}if(total==0.0)return gsai_learn_api->null();return gsai_learn_api->number(1.0-res/total);}
static GSValue gsai_learn_classification_report_fn(GSValue*a,size_t n){
 if(n<2||a[0].type!=V_ARRAY||a[1].type!=V_ARRAY)return gsai_learn_api->null();size_t count=gsai_learn_api->array_count(a[0]);if(!count||count!=gsai_learn_api->array_count(a[1])||count>gsai_learn_LIMIT)return gsai_learn_api->null();
 double positive=1.0;if(n>2){if(a[2].type!=V_NUMBER)return gsai_learn_api->null();positive=gsai_learn_val(a[2]);}
 size_t tp=0,fp=0,fn=0,tn=0;for(size_t i=0;i<count;i++){GSValue t=gsai_learn_api->array_get(a[0],i),p=gsai_learn_api->array_get(a[1],i);if(t.type!=V_NUMBER||p.type!=V_NUMBER||!isfinite(gsai_learn_val(t))||!isfinite(gsai_learn_val(p)))return gsai_learn_api->null();int ti=gsai_learn_val(t)==positive,pi=gsai_learn_val(p)==positive;if(ti&&pi)tp++;else if(!ti&&pi)fp++;else if(ti&&!pi)fn++;else tn++;}
 double precision=(tp+fp)?(double)tp/(double)(tp+fp):0.0,recall=(tp+fn)?(double)tp/(double)(tp+fn):0.0;double f1=(precision+recall)>0.0?2.0*precision*recall/(precision+recall):0.0;
 GSValue o=gsai_learn_api->object();gsai_learn_api->object_set(&o,"positive_label",gsai_learn_api->number(positive));gsai_learn_api->object_set(&o,"true_positive",gsai_learn_api->number((double)tp));gsai_learn_api->object_set(&o,"false_positive",gsai_learn_api->number((double)fp));gsai_learn_api->object_set(&o,"false_negative",gsai_learn_api->number((double)fn));gsai_learn_api->object_set(&o,"true_negative",gsai_learn_api->number((double)tn));gsai_learn_api->object_set(&o,"precision",gsai_learn_api->number(precision));gsai_learn_api->object_set(&o,"recall",gsai_learn_api->number(recall));gsai_learn_api->object_set(&o,"f1",gsai_learn_api->number(f1));return o;
}
static double gsai_learn_logistic_sigmoid(double z){if(z>=0){double e=exp(-z);return 1.0/(1.0+e);}double e=exp(z);return e/(1.0+e);}
static GSValue gsai_learn_train_logistic_fn(GSValue*a,size_t n){
 size_t rows,features;if(n<4||!gsai_learn_dims(a[0],&rows,&features)||!rows||!features||a[1].type!=V_ARRAY||gsai_learn_api->array_count(a[1])!=rows||a[2].type!=V_NUMBER||a[3].type!=V_NUMBER)return gsai_learn_api->null();
 double ed=gsai_learn_val(a[2]),lr=gsai_learn_val(a[3]),l2=0.0;if(n>4){if(a[4].type!=V_NUMBER)return gsai_learn_api->null();l2=gsai_learn_val(a[4]);}
 if(ed<1||ed>100000||floor(ed)!=ed||!(lr>0)||!isfinite(lr)||l2<0||!isfinite(l2)||rows>gsai_learn_LIMIT/features)return gsai_learn_api->null();size_t epochs=(size_t)ed;
 for(size_t i=0;i<rows;i++){GSValue y=gsai_learn_api->array_get(a[1],i);if(y.type!=V_NUMBER||(gsai_learn_val(y)!=0.0&&gsai_learn_val(y)!=1.0))return gsai_learn_api->null();}
 double*w=calloc(features,sizeof(*w)),*g=calloc(features,sizeof(*g));if(!w||!g){free(w);free(g);return gsai_learn_api->null();}double bias=0.0,loss=0.0;
 for(size_t ep=0;ep<epochs;ep++){for(size_t j=0;j<features;j++)g[j]=0.0;double gb=0.0;loss=0.0;
  for(size_t i=0;i<rows;i++){GSValue row=gsai_learn_api->array_get(a[0],i);double z=bias;for(size_t j=0;j<features;j++)z+=gsai_learn_val(gsai_learn_api->array_get(row,j))*w[j];double p=gsai_learn_logistic_sigmoid(z),y=gsai_learn_val(gsai_learn_api->array_get(a[1],i));if(!isfinite(p)){free(w);free(g);return gsai_learn_api->null();}double clipped=p<1e-15?1e-15:(p>1.0-1e-15?1.0-1e-15:p);loss-=y*log(clipped)+(1.0-y)*log(1.0-clipped);double d=(p-y)/(double)rows;gb+=d;for(size_t j=0;j<features;j++)g[j]+=d*gsai_learn_val(gsai_learn_api->array_get(row,j));}
  loss/=(double)rows;for(size_t j=0;j<features;j++){loss+=0.5*l2*w[j]*w[j];w[j]-=lr*(g[j]+l2*w[j]);}bias-=lr*gb;if(!isfinite(loss)||!isfinite(bias)){free(w);free(g);return gsai_learn_api->null();}
 }
 GSValue model=gsai_learn_api->object(),weights=gsai_learn_api->array();for(size_t j=0;j<features;j++)gsai_learn_api->array_push(&weights,gsai_learn_api->number(w[j]));gsai_learn_api->object_set(&model,"kind",gsai_learn_api->string("binary_logistic_regression"));gsai_learn_api->object_set(&model,"weights",weights);gsai_learn_api->object_set(&model,"bias",gsai_learn_api->number(bias));gsai_learn_api->object_set(&model,"features",gsai_learn_api->number((double)features));gsai_learn_api->object_set(&model,"epochs",gsai_learn_api->number((double)epochs));gsai_learn_api->object_set(&model,"learning_rate",gsai_learn_api->number(lr));gsai_learn_api->object_set(&model,"l2",gsai_learn_api->number(l2));gsai_learn_api->object_set(&model,"loss",gsai_learn_api->number(loss));free(w);free(g);return model;
}
static GSValue gsai_learn_logistic_predict_fn(GSValue*a,size_t n,int classes){
 size_t rows,features;if(n<2||!gsai_learn_dims(a[0],&rows,&features)||a[1].type!=V_OBJECT)return gsai_learn_api->null();GSValue model=a[1],fv=gsai_learn_api->object_get(model,"features"),weights=gsai_learn_api->object_get(model,"weights"),bv=gsai_learn_api->object_get(model,"bias");
 if(fv.type!=V_NUMBER||bv.type!=V_NUMBER||fv.as.number!=(double)features||weights.type!=V_ARRAY||gsai_learn_api->array_count(weights)!=features)return gsai_learn_api->null();
 double threshold=0.5;if(n>2){if(a[2].type!=V_NUMBER)return gsai_learn_api->null();threshold=gsai_learn_val(a[2]);if(threshold<0||threshold>1||!isfinite(threshold))return gsai_learn_api->null();}
 GSValue out=gsai_learn_api->array();for(size_t i=0;i<rows;i++){GSValue row=gsai_learn_api->array_get(a[0],i);double z=gsai_learn_val(bv);for(size_t j=0;j<features;j++){GSValue w=gsai_learn_api->array_get(weights,j);if(w.type!=V_NUMBER)return gsai_learn_api->null();z+=gsai_learn_val(gsai_learn_api->array_get(row,j))*gsai_learn_val(w);}double p=gsai_learn_logistic_sigmoid(z);if(!isfinite(p))return gsai_learn_api->null();gsai_learn_api->array_push(&out,gsai_learn_api->number(classes?(p>=threshold?1.0:0.0):p));}return out;
}
static GSValue gsai_learn_predict_proba_fn(GSValue*a,size_t n){return gsai_learn_logistic_predict_fn(a,n,0);}
static GSValue gsai_learn_predict_logistic_fn(GSValue*a,size_t n){return gsai_learn_logistic_predict_fn(a,n,1);}
static GSValue gsai_learn_info_fn(GSValue*a,size_t n){(void)a;(void)n;GSValue o=gsai_learn_api->object();gsai_learn_api->object_set(&o,"name",gsai_learn_api->string("gs_learn"));gsai_learn_api->object_set(&o,"version",gsai_learn_api->string("0.1.0"));gsai_learn_api->object_set(&o,"status",gsai_learn_api->string("preprocessing and evaluation foundation; estimator parity not implemented"));return o;}
GSValue gsai_init_learn(const GSNativeAPI*native_api){gsai_learn_api=native_api;GSValue m=gsai_learn_api->object();gsai_learn_api->object_set(&m,"info",gsai_learn_api->native(gsai_learn_info_fn));gsai_learn_api->object_set(&m,"train_test_split",gsai_learn_api->native(gsai_learn_split_fn));gsai_learn_api->object_set(&m,"standardize",gsai_learn_api->native(gsai_learn_standardize_fn));gsai_learn_api->object_set(&m,"mean_squared_error",gsai_learn_api->native(gsai_learn_mse_fn));gsai_learn_api->object_set(&m,"accuracy_score",gsai_learn_api->native(gsai_learn_accuracy_fn));gsai_learn_api->object_set(&m,"mean_absolute_error",gsai_learn_api->native(gsai_learn_mae_fn));gsai_learn_api->object_set(&m,"root_mean_squared_error",gsai_learn_api->native(gsai_learn_rmse_fn));gsai_learn_api->object_set(&m,"r2_score",gsai_learn_api->native(gsai_learn_r2_fn));gsai_learn_api->object_set(&m,"classification_report",gsai_learn_api->native(gsai_learn_classification_report_fn));gsai_learn_api->object_set(&m,"train_logistic",gsai_learn_api->native(gsai_learn_train_logistic_fn));gsai_learn_api->object_set(&m,"predict_proba",gsai_learn_api->native(gsai_learn_predict_proba_fn));gsai_learn_api->object_set(&m,"predict_logistic",gsai_learn_api->native(gsai_learn_predict_logistic_fn));return m;}


/* ===== gs_autograd ===== */

/* Scalar reverse-mode autodiff. Handles are integer node IDs in a bounded,
 * per-module graph. Call reset() between independent graphs. */
#define gsai_autograd_AD_LIMIT ((size_t)1000000)
typedef struct { double value, grad; size_t left, right; unsigned char op; } ADNode;
enum { AD_LEAF=0, AD_ADD, AD_MUL, AD_NEG, AD_EXP, AD_LOG, AD_RELU, AD_SIGMOID, AD_POW };
static const GSNativeAPI *gsai_autograd_api;
static ADNode *nodes;
static size_t node_count, node_capacity;
static int gsai_autograd_valid_id(GSValue v,size_t *id){
 if(v.type!=V_NUMBER)return 0;double x=gsai_autograd_api->number_value(v);
 if(!isfinite(x)||x<0.0||floor(x)!=x||x>=(double)node_count)return 0;
 *id=(size_t)x;return 1;
}
static GSValue gsai_autograd_handle(size_t id){return gsai_autograd_api->number((double)id);}
static GSValue gsai_autograd_reset_fn(GSValue*a,size_t n){(void)a;(void)n;free(nodes);nodes=NULL;node_count=node_capacity=0;return gsai_autograd_api->number(0);}
static GSValue gsai_autograd_append_node(double value,size_t l,size_t r,unsigned char op){
 if(!isfinite(value)||node_count>=gsai_autograd_AD_LIMIT)return gsai_autograd_api->null();
 if(node_count==node_capacity){size_t cap=node_capacity?node_capacity*2:256;if(cap>gsai_autograd_AD_LIMIT)cap=gsai_autograd_AD_LIMIT;ADNode*p=realloc(nodes,cap*sizeof(*p));if(!p)return gsai_autograd_api->null();nodes=p;node_capacity=cap;}
 size_t id=node_count++;nodes[id]=(ADNode){value,0.0,l,r,op};return gsai_autograd_handle(id);
}
static GSValue gsai_autograd_variable_fn(GSValue*a,size_t n){if(!n||a[0].type!=V_NUMBER)return gsai_autograd_api->null();double x=gsai_autograd_api->number_value(a[0]);if(!isfinite(x))return gsai_autograd_api->null();return gsai_autograd_append_node(x,0,0,AD_LEAF);}
static int gsai_autograd_binary_ids(GSValue*a,size_t n,size_t*l,size_t*r){return n>=2&&gsai_autograd_valid_id(a[0],l)&&gsai_autograd_valid_id(a[1],r);}
static GSValue gsai_autograd_add_fn(GSValue*a,size_t n){size_t l,r;if(!gsai_autograd_binary_ids(a,n,&l,&r))return gsai_autograd_api->null();return gsai_autograd_append_node(nodes[l].value+nodes[r].value,l,r,AD_ADD);}
static GSValue gsai_autograd_mul_fn(GSValue*a,size_t n){size_t l,r;if(!gsai_autograd_binary_ids(a,n,&l,&r))return gsai_autograd_api->null();return gsai_autograd_append_node(nodes[l].value*nodes[r].value,l,r,AD_MUL);}
static GSValue gsai_autograd_neg_fn(GSValue*a,size_t n){size_t i;if(!n||!gsai_autograd_valid_id(a[0],&i))return gsai_autograd_api->null();return gsai_autograd_append_node(-nodes[i].value,i,0,AD_NEG);}
static GSValue gsai_autograd_unary_fn(GSValue*a,size_t n,unsigned char op){size_t i;if(!n||!gsai_autograd_valid_id(a[0],&i))return gsai_autograd_api->null();double x=nodes[i].value,y=0;
 if(op==AD_EXP)y=exp(x);else if(op==AD_LOG){if(!(x>0))return gsai_autograd_api->null();y=log(x);}else if(op==AD_RELU)y=x>0?x:0;else if(op==AD_SIGMOID){if(x>=0){double z=exp(-x);y=1/(1+z);}else{double z=exp(x);y=z/(1+z);}}
 return gsai_autograd_append_node(y,i,0,op);
}
static GSValue gsai_autograd_exp_fn(GSValue*a,size_t n){return gsai_autograd_unary_fn(a,n,AD_EXP);}
static GSValue gsai_autograd_log_fn(GSValue*a,size_t n){return gsai_autograd_unary_fn(a,n,AD_LOG);}
static GSValue gsai_autograd_relu_fn(GSValue*a,size_t n){return gsai_autograd_unary_fn(a,n,AD_RELU);}
static GSValue gsai_autograd_sigmoid_fn(GSValue*a,size_t n){return gsai_autograd_unary_fn(a,n,AD_SIGMOID);}
static GSValue gsai_autograd_pow_fn(GSValue*a,size_t n){size_t l,r;if(!gsai_autograd_binary_ids(a,n,&l,&r))return gsai_autograd_api->null();double x=nodes[l].value,y=nodes[r].value;if(x<0&&floor(y)!=y)return gsai_autograd_api->null();double z=pow(x,y);if(!isfinite(z))return gsai_autograd_api->null();return gsai_autograd_append_node(z,l,r,AD_POW);}
static GSValue gsai_autograd_backward_fn(GSValue*a,size_t n){
 size_t root;if(!n||!gsai_autograd_valid_id(a[0],&root))return gsai_autograd_api->null();for(size_t i=0;i<node_count;i++)nodes[i].grad=0;nodes[root].grad=1;
 for(size_t k=root+1;k>0;k--){size_t i=k-1;ADNode*q=&nodes[i];double g=q->grad;if(q->op==AD_LEAF)continue;
  if(q->op==AD_ADD){nodes[q->left].grad+=g;nodes[q->right].grad+=g;}
  else if(q->op==AD_MUL){nodes[q->left].grad+=g*nodes[q->right].value;nodes[q->right].grad+=g*nodes[q->left].value;}
  else if(q->op==AD_NEG)nodes[q->left].grad-=g;
  else if(q->op==AD_EXP)nodes[q->left].grad+=g*q->value;
  else if(q->op==AD_LOG)nodes[q->left].grad+=g/nodes[q->left].value;
  else if(q->op==AD_RELU){if(nodes[q->left].value>0)nodes[q->left].grad+=g;}
  else if(q->op==AD_SIGMOID)nodes[q->left].grad+=g*q->value*(1-q->value);
  else if(q->op==AD_POW){double x=nodes[q->left].value,y=nodes[q->right].value;if(x!=0)nodes[q->left].grad+=g*y*pow(x,y-1);if(x>0)nodes[q->right].grad+=g*q->value*log(x);}
 }
 return gsai_autograd_api->number(nodes[root].value);
}
static GSValue gsai_autograd_grad_fn(GSValue*a,size_t n){size_t i;if(!n||!gsai_autograd_valid_id(a[0],&i))return gsai_autograd_api->null();return gsai_autograd_api->number(nodes[i].grad);}
static GSValue gsai_autograd_value_fn(GSValue*a,size_t n){size_t i;if(!n||!gsai_autograd_valid_id(a[0],&i))return gsai_autograd_api->null();return gsai_autograd_api->number(nodes[i].value);}
static GSValue gsai_autograd_zero_grad_fn(GSValue*a,size_t n){(void)a;(void)n;for(size_t i=0;i<node_count;i++)nodes[i].grad=0;return gsai_autograd_api->number((double)node_count);}
static GSValue gsai_autograd_info_fn(GSValue*a,size_t n){(void)a;(void)n;GSValue o=gsai_autograd_api->object();gsai_autograd_api->object_set(&o,"name",gsai_autograd_api->string("gs_autograd"));gsai_autograd_api->object_set(&o,"version",gsai_autograd_api->string("0.2.0"));gsai_autograd_api->object_set(&o,"mode",gsai_autograd_api->string("reverse-mode scalar computation graph"));gsai_autograd_api->object_set(&o,"ops",gsai_autograd_api->string("add,mul,neg,pow,exp,log,relu,sigmoid"));gsai_autograd_api->object_set(&o,"node_count",gsai_autograd_api->number((double)node_count));return o;}
GSValue gsai_init_autograd(const GSNativeAPI*native_api){gsai_autograd_api=native_api;GSValue m=gsai_autograd_api->object();gsai_autograd_api->object_set(&m,"info",gsai_autograd_api->native(gsai_autograd_info_fn));gsai_autograd_api->object_set(&m,"reset",gsai_autograd_api->native(gsai_autograd_reset_fn));gsai_autograd_api->object_set(&m,"variable",gsai_autograd_api->native(gsai_autograd_variable_fn));gsai_autograd_api->object_set(&m,"add",gsai_autograd_api->native(gsai_autograd_add_fn));gsai_autograd_api->object_set(&m,"mul",gsai_autograd_api->native(gsai_autograd_mul_fn));gsai_autograd_api->object_set(&m,"neg",gsai_autograd_api->native(gsai_autograd_neg_fn));gsai_autograd_api->object_set(&m,"pow",gsai_autograd_api->native(gsai_autograd_pow_fn));gsai_autograd_api->object_set(&m,"exp",gsai_autograd_api->native(gsai_autograd_exp_fn));gsai_autograd_api->object_set(&m,"log",gsai_autograd_api->native(gsai_autograd_log_fn));gsai_autograd_api->object_set(&m,"relu",gsai_autograd_api->native(gsai_autograd_relu_fn));gsai_autograd_api->object_set(&m,"sigmoid",gsai_autograd_api->native(gsai_autograd_sigmoid_fn));gsai_autograd_api->object_set(&m,"backward",gsai_autograd_api->native(gsai_autograd_backward_fn));gsai_autograd_api->object_set(&m,"grad",gsai_autograd_api->native(gsai_autograd_grad_fn));gsai_autograd_api->object_set(&m,"value",gsai_autograd_api->native(gsai_autograd_value_fn));gsai_autograd_api->object_set(&m,"zero_grad",gsai_autograd_api->native(gsai_autograd_zero_grad_fn));return m;}


/* ===== gs_checkpoint ===== */
#define gsai_checkpoint__POSIX_C_SOURCE 200809L

#define gsai_checkpoint_CKPT_LIMIT ((size_t)10000000)
static const GSNativeAPI *gsai_checkpoint_api;
typedef struct { char magic[8]; uint32_t version; uint32_t dtype; uint64_t count; uint64_t checksum; } Header;
static uint64_t gsai_checkpoint_hash_bytes(const unsigned char*p,size_t n){uint64_t h=UINT64_C(1469598103934665603);for(size_t i=0;i<n;i++){h^=p[i];h*=UINT64_C(1099511628211);}return h;}
static GSValue gsai_checkpoint_save_fn(GSValue*a,size_t n){
 if(n<2||!gsai_checkpoint_api->cstring(a[0])||a[1].type!=V_ARRAY)return gsai_checkpoint_api->boolean(0);
 const char*path=gsai_checkpoint_api->cstring(a[0]);size_t count=gsai_checkpoint_api->array_count(a[1]);if(!count||count>gsai_checkpoint_CKPT_LIMIT||strlen(path)>4000)return gsai_checkpoint_api->boolean(0);
 if(count>SIZE_MAX/sizeof(double))return gsai_checkpoint_api->boolean(0);double*data=malloc(count*sizeof(*data));if(!data)return gsai_checkpoint_api->boolean(0);
 for(size_t i=0;i<count;i++){GSValue v=gsai_checkpoint_api->array_get(a[1],i);if(v.type!=V_NUMBER||!isfinite(gsai_checkpoint_api->number_value(v))){free(data);return gsai_checkpoint_api->boolean(0);}data[i]=gsai_checkpoint_api->number_value(v);}
 Header h={{'G','S','C','K','P','T','1','\0'},1,1,(uint64_t)count,gsai_checkpoint_hash_bytes((const unsigned char*)data,count*sizeof(*data))};
 size_t plen=strlen(path);char*tmp=malloc(plen+5);if(!tmp){free(data);return gsai_checkpoint_api->boolean(0);}memcpy(tmp,path,plen);memcpy(tmp+plen,".tmp",5);
 FILE*f=fopen(tmp,"wb");int ok=f!=NULL;if(ok)ok=fwrite(&h,sizeof(h),1,f)==1&&fwrite(data,sizeof(*data),count,f)==count;
 if(f&&fclose(f)!=0)ok=0;if(ok)ok=rename(tmp,path)==0;if(!ok)remove(tmp);free(tmp);free(data);return gsai_checkpoint_api->boolean(ok);
}
static GSValue gsai_checkpoint_load_fn(GSValue*a,size_t n){
 if(!n||!gsai_checkpoint_api->cstring(a[0]))return gsai_checkpoint_api->null();FILE*f=fopen(gsai_checkpoint_api->cstring(a[0]),"rb");if(!f)return gsai_checkpoint_api->null();Header h;int ok=fread(&h,sizeof(h),1,f)==1;
 const char expected[8]={'G','S','C','K','P','T','1','\0'};
 if(!ok||memcmp(h.magic,expected,sizeof(expected))||h.version!=1||h.dtype!=1||!h.count||h.count>gsai_checkpoint_CKPT_LIMIT||h.count>SIZE_MAX/sizeof(double)){fclose(f);return gsai_checkpoint_api->null();}
 size_t count=(size_t)h.count;double*data=malloc(count*sizeof(*data));if(!data){fclose(f);return gsai_checkpoint_api->null();}
 ok=fread(data,sizeof(*data),count,f)==count;int extra=fgetc(f);if(extra!=EOF)ok=0;if(fclose(f)!=0)ok=0;
 if(ok&&gsai_checkpoint_hash_bytes((const unsigned char*)data,count*sizeof(*data))!=h.checksum)ok=0;
 GSValue out=gsai_checkpoint_api->null();if(ok){out=gsai_checkpoint_api->array();for(size_t i=0;i<count;i++){if(!isfinite(data[i])){out=gsai_checkpoint_api->null();break;}gsai_checkpoint_api->array_push(&out,gsai_checkpoint_api->number(data[i]));}}
 free(data);return out;
}
static GSValue gsai_checkpoint_info_fn(GSValue*a,size_t n){(void)a;(void)n;GSValue o=gsai_checkpoint_api->object();gsai_checkpoint_api->object_set(&o,"name",gsai_checkpoint_api->string("gs_checkpoint"));gsai_checkpoint_api->object_set(&o,"version",gsai_checkpoint_api->string("0.1.0"));gsai_checkpoint_api->object_set(&o,"format",gsai_checkpoint_api->string("GSCKPT1 versioned native-endian double vector; checksum validated"));gsai_checkpoint_api->object_set(&o,"scope",gsai_checkpoint_api->string("numeric parameter vectors only; full model metadata is caller-managed"));return o;}
GSValue gsai_init_checkpoint(const GSNativeAPI*native_api){gsai_checkpoint_api=native_api;GSValue m=gsai_checkpoint_api->object();gsai_checkpoint_api->object_set(&m,"info",gsai_checkpoint_api->native(gsai_checkpoint_info_fn));gsai_checkpoint_api->object_set(&m,"save",gsai_checkpoint_api->native(gsai_checkpoint_save_fn));gsai_checkpoint_api->object_set(&m,"load",gsai_checkpoint_api->native(gsai_checkpoint_load_fn));return m;}


/* ===== gs_cortex ===== */
#define gsai_cortex__POSIX_C_SOURCE 200809L

/*
 * gs_cortex — native AI/ML foundation utilities for data ingestion,
 * document cleaning, tokenization, dataset writing, and a small native
 * baseline model with no external ML framework dependency.
 * The baseline is intentionally simple; it is not a deep neural network.
 * All returned strings are copied by the greenServeFE value API before
 * temporary buffers are released.
 */
#define gsai_cortex_CORTEX_BODY_LIMIT (8u * 1024u * 1024u)
#define gsai_cortex_CORTEX_TOKEN_LIMIT 200000u
#define gsai_cortex_CORTEX_VOCAB_LIMIT 20000u
#define gsai_cortex_CORTEX_PAIR_LIMIT 200000u
#define gsai_cortex_CORTEX_DEFAULT_AGENT "greenServeFE-gs_cortex/1.0 (+https://github.com/dominexmacedon-docs/greenServeFE-build)"

static const GSNativeAPI *gsai_cortex_api;
typedef struct { char *p; size_t n, cap; } Buffer;
typedef struct { char *word; uint64_t count; } Word;
typedef struct { uint32_t from, to; uint32_t count; } Pair;
static Word *vocab;
static size_t vocab_n, vocab_cap;
static Pair *pairs;
static size_t pairs_n, pairs_cap;
static uint64_t gsai_cortex_rng_state = UINT64_C(0x9e3779b97f4a7c15);

static int gsai_cortex_reserve(Buffer *b, size_t extra) {
    if (extra > SIZE_MAX - b->n - 1) return 0;
    size_t need = b->n + extra + 1;
    if (need <= b->cap) return 1;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) { cap = need; break; }
        cap *= 2;
    }
    char *p = realloc(b->p, cap);
    if (!p) return 0;
    b->p = p; b->cap = cap;
    if (!b->n) b->p[0] = '\0';
    return 1;
}
static int gsai_cortex_append_n(Buffer *b, const char *s, size_t n) {
    if (!s || !gsai_cortex_reserve(b, n)) return 0;
    memcpy(b->p + b->n, s, n); b->n += n; b->p[b->n] = '\0';
    return 1;
}
static int gsai_cortex_append_s(Buffer *b, const char *s) { return s ? gsai_cortex_append_n(b, s, strlen(s)) : 0; }
static int gsai_cortex_append_c(Buffer *b, char c) { return gsai_cortex_append_n(b, &c, 1); }
static void gsai_cortex_trim_buffer(Buffer *b) {
    if (!b->p) return;
    while (b->n && isspace((unsigned char)b->p[b->n-1])) b->p[--b->n] = '\0';
    size_t i = 0;
    while (i < b->n && isspace((unsigned char)b->p[i])) i++;
    if (i) { memmove(b->p, b->p+i, b->n-i); b->n -= i; b->p[b->n] = '\0'; }
}
static GSValue gsai_cortex_str_value(const char *s) { return gsai_cortex_api->string(s ? s : ""); }
static const char *gsai_cortex_arg_string(GSValue *a, size_t n, size_t i) {
    return i < n ? gsai_cortex_api->cstring(a[i]) : NULL;
}
static int gsai_cortex_ci_equal_n(const char *a, size_t n, const char *b) {
    return strlen(b) == n && strncasecmp(a, b, n) == 0;
}
static int gsai_cortex_starts_ci(const char *s, const char *prefix) {
    return strncasecmp(s, prefix, strlen(prefix)) == 0;
}
static int gsai_cortex_is_word_byte(unsigned char c) { return isalnum(c) || c >= 0x80 || c == '_' || c == '\''; }

static int gsai_cortex_decode_entity(Buffer *out, const char *s, size_t n) {
    struct Entity { const char *name; const char *value; };
    static const struct Entity entities[] = {
        {"amp","&"},{"lt","<"},{"gt",">"},{"quot","\""},{"apos","'"},
        {"nbsp"," "},{"ndash","-"},{"mdash","-"},{"lsquo","'"},{"rsquo","'"},
        {"ldquo","\""},{"rdquo","\""},{"hellip","..."},{"copy","(c)"},{"reg","(R)"}
    };
    if (n >= 3 && s[0] == '#') {
        char *end = NULL; errno = 0;
        long v;
        if (n > 2 && (s[1] == 'x' || s[1] == 'X')) {
            char tmp[24]; size_t z = n-2; if (!z || z >= sizeof tmp) return gsai_cortex_append_n(out, "&", 1);
            memcpy(tmp, s+2, z); tmp[z] = 0; v = strtol(tmp, &end, 16);
        } else {
            char tmp[24]; size_t z = n-1; if (!z || z >= sizeof tmp) return gsai_cortex_append_n(out, "&", 1);
            memcpy(tmp, s+1, z); tmp[z] = 0; v = strtol(tmp, &end, 10);
        }
        if (!errno && end && *end == 0 && v > 0 && v <= 0x10ffff && !(v >= 0xd800 && v <= 0xdfff)) {
            char u[4]; size_t z;
            if (v < 0x80) { u[0]=(char)v; z=1; }
            else if (v < 0x800) { u[0]=(char)(0xc0|(v>>6)); u[1]=(char)(0x80|(v&63)); z=2; }
            else if (v < 0x10000) { u[0]=(char)(0xe0|(v>>12)); u[1]=(char)(0x80|((v>>6)&63)); u[2]=(char)(0x80|(v&63)); z=3; }
            else { u[0]=(char)(0xf0|(v>>18)); u[1]=(char)(0x80|((v>>12)&63)); u[2]=(char)(0x80|((v>>6)&63)); u[3]=(char)(0x80|(v&63)); z=4; }
            return gsai_cortex_append_n(out,u,z);
        }
    }
    for (size_t i=0; i<sizeof entities/sizeof entities[0]; i++)
        if (gsai_cortex_ci_equal_n(s,n,entities[i].name)) return gsai_cortex_append_s(out,entities[i].value);
    return gsai_cortex_append_n(out, "&", 1) && gsai_cortex_append_n(out, s, n) && gsai_cortex_append_c(out, ';');
}

/* HTML text extraction: suppresses script/style/template/noscript and comments,
   decodes common/numeric entities, and inserts separators at block boundaries. */
static char *gsai_cortex_html_to_text(const char *html) {
    if (!html) return NULL;
    Buffer out={0}; int in_comment=0;
    char suppressed[16]=""; size_t suppressed_n=0;
    for (size_t i=0; html[i]; ) {
        if (in_comment) {
            if (strncmp(html+i,"-->",3)==0) { in_comment=0; i+=3; } else i++;
            continue;
        }
        if (strncmp(html+i,"<!--",4)==0) { in_comment=1; i+=4; continue; }
        if (html[i]=='<') {
            size_t j=i+1; int closing=0;
            if (html[j]=='/') { closing=1; j++; }
            while (isspace((unsigned char)html[j])) j++;
            size_t k=j; while (isalpha((unsigned char)html[k]) || isdigit((unsigned char)html[k]) || html[k]=='-' || html[k]==':') k++;
            size_t tn=k-j;
            if (tn && tn < sizeof suppressed) {
                if (!closing && (gsai_cortex_ci_equal_n(html+j,tn,"script") || gsai_cortex_ci_equal_n(html+j,tn,"style") ||
                    gsai_cortex_ci_equal_n(html+j,tn,"template") || gsai_cortex_ci_equal_n(html+j,tn,"noscript"))) {
                    memcpy(suppressed,html+j,tn); suppressed[tn]=0; suppressed_n=tn;
                } else if (closing && suppressed_n && gsai_cortex_ci_equal_n(html+j,tn,suppressed)) {
                    suppressed[0]=0; suppressed_n=0;
                }
            }
            int q=0; size_t end=k;
            while (html[end]) { char c=html[end]; if (q) { if (c==q) q=0; } else if (c=='"'||c=='\'') q=c; else if (c=='>') break; end++; }
            if (!html[end]) { if (!suppressed_n) gsai_cortex_append_c(&out,' '); break; }
            if (!suppressed_n) {
                if ((tn && (gsai_cortex_ci_equal_n(html+j,tn,"br") || gsai_cortex_ci_equal_n(html+j,tn,"p") ||
                    gsai_cortex_ci_equal_n(html+j,tn,"div") || gsai_cortex_ci_equal_n(html+j,tn,"li") ||
                    gsai_cortex_ci_equal_n(html+j,tn,"h1") || gsai_cortex_ci_equal_n(html+j,tn,"h2") ||
                    gsai_cortex_ci_equal_n(html+j,tn,"h3") || gsai_cortex_ci_equal_n(html+j,tn,"tr") ||
                    gsai_cortex_ci_equal_n(html+j,tn,"section") || gsai_cortex_ci_equal_n(html+j,tn,"article") ||
                    gsai_cortex_ci_equal_n(html+j,tn,"header") || gsai_cortex_ci_equal_n(html+j,tn,"footer")))) gsai_cortex_append_c(&out,' ');
            }
            i=end+1; continue;
        }
        if (!suppressed_n) {
            if (html[i]=='&') {
                size_t j=i+1; while (html[j] && j-i<=16 && html[j]!=';' &&
                    (isalnum((unsigned char)html[j]) || html[j]=='#')) j++;
                if (html[j]==';' && j>i+1 && j-i<=16) {
                    gsai_cortex_decode_entity(&out,html+i+1,j-i-1); i=j+1; continue;
                }
            }
            unsigned char c=(unsigned char)html[i++];
            if (isspace(c)) gsai_cortex_append_c(&out,' '); else gsai_cortex_append_c(&out,(char)c);
        } else i++;
    }
    gsai_cortex_trim_buffer(&out);
    if (!out.p) return calloc(1,1);
    return out.p;
}
static GSValue gsai_cortex_clean_html_fn(GSValue *a,size_t n) {
    const char *s=gsai_cortex_arg_string(a,n,0); if(!s)return gsai_cortex_api->null();
    char *p=gsai_cortex_html_to_text(s); if(!p)return gsai_cortex_api->null(); GSValue v=gsai_cortex_str_value(p); free(p); return v;
}
static GSValue gsai_cortex_clean_text_fn(GSValue *a,size_t n) {
    const char *s=gsai_cortex_arg_string(a,n,0); if(!s)return gsai_cortex_api->null();
    Buffer b={0}; int pending=0;
    for(size_t i=0;s[i];i++) {
        unsigned char c=(unsigned char)s[i];
        if(isspace(c) || c==0x7f) { pending=b.n>0; continue; }
        if(pending) { if(!gsai_cortex_append_c(&b,' ')){free(b.p);return gsai_cortex_api->null();} pending=0; }
        if(!gsai_cortex_append_c(&b,(char)c)){free(b.p);return gsai_cortex_api->null();}
    }
    gsai_cortex_trim_buffer(&b); GSValue v=gsai_cortex_str_value(b.p?b.p:""); free(b.p); return v;
}
static GSValue gsai_cortex_tokenize_fn(GSValue *a,size_t n) {
    const char *s=gsai_cortex_arg_string(a,n,0); if(!s)return gsai_cortex_api->null();
    GSValue out=gsai_cortex_api->array(); size_t i=0, count=0;
    while(s[i] && count<gsai_cortex_CORTEX_TOKEN_LIMIT) {
        while(s[i] && !gsai_cortex_is_word_byte((unsigned char)s[i])) i++;
        size_t start=i;
        while(s[i] && gsai_cortex_is_word_byte((unsigned char)s[i])) i++;
        if(i>start) {
            size_t z=i-start; if(z>4096) z=4096;
            char *word=malloc(z+1); if(!word)return gsai_cortex_api->null();
            memcpy(word,s+start,z); word[z]=0;
            gsai_cortex_api->array_push(&out,gsai_cortex_str_value(word)); free(word); count++;
        }
    }
    return out;
}
static GSValue gsai_cortex_html_tags_fn(GSValue *a,size_t n) {
    const char *s=gsai_cortex_arg_string(a,n,0); if(!s)return gsai_cortex_api->null();
    GSValue out=gsai_cortex_api->array(); size_t i=0,count=0;
    while(s[i] && count<gsai_cortex_CORTEX_TOKEN_LIMIT) {
        if(s[i++]!='<') continue;
        if(s[i]=='!'||s[i]=='?'||s[i]=='/') { while(s[i]&&s[i]!='>')i++; continue; }
        while(isspace((unsigned char)s[i]))i++;
        size_t st=i; while(isalnum((unsigned char)s[i])||s[i]=='-'||s[i]==':')i++;
        if(i>st) {
            size_t z=i-st; char *tag=malloc(z+1); if(!tag)return gsai_cortex_api->null();
            for(size_t j=0;j<z;j++)tag[j]=(char)tolower((unsigned char)s[st+j]);
            tag[z]=0; gsai_cortex_api->array_push(&out,gsai_cortex_str_value(tag));free(tag);count++;
        }
        while(s[i]&&s[i]!='>')i++;
    }
    return out;
}

typedef struct { Buffer body; int overflow; } HttpBody;
static size_t gsai_cortex_curl_body_cb(char *p,size_t size,size_t nmemb,void *ud) {
    if(size && nmemb>SIZE_MAX/size)return 0;
    size_t z=size*nmemb; HttpBody *b=ud;
    if(z>gsai_cortex_CORTEX_BODY_LIMIT-b->body.n){b->overflow=1;return 0;}
    return gsai_cortex_append_n(&b->body,p,z)?z:0;
}
static int gsai_cortex_safe_http_url(const char *url) {
    return url && (gsai_cortex_starts_ci(url,"https://") || gsai_cortex_starts_ci(url,"http://")) &&
        !strchr(url,'\n') && !strchr(url,'\r');
}
static GSValue gsai_cortex_fetch_fn(GSValue *a,size_t n) {
    const char *url=gsai_cortex_arg_string(a,n,0);
    if(!gsai_cortex_safe_http_url(url))return gsai_cortex_api->null();
    if(curl_global_init(CURL_GLOBAL_DEFAULT)!=CURLE_OK)return gsai_cortex_api->null();
    CURL *c=curl_easy_init(); if(!c)return gsai_cortex_api->null();
    HttpBody b={{0},0}; long status=0; char *ctype=NULL; char *effective=NULL;
    curl_easy_setopt(c,CURLOPT_URL,url);
    curl_easy_setopt(c,CURLOPT_PROTOCOLS_STR,"http,https");
    curl_easy_setopt(c,CURLOPT_REDIR_PROTOCOLS_STR,"http,https");
    curl_easy_setopt(c,CURLOPT_FOLLOWLOCATION,1L);
    curl_easy_setopt(c,CURLOPT_MAXREDIRS,5L);
    curl_easy_setopt(c,CURLOPT_CONNECTTIMEOUT_MS,8000L);
    curl_easy_setopt(c,CURLOPT_TIMEOUT_MS,20000L);
    curl_easy_setopt(c,CURLOPT_NOSIGNAL,1L);
    curl_easy_setopt(c,CURLOPT_SSL_VERIFYPEER,1L);
    curl_easy_setopt(c,CURLOPT_SSL_VERIFYHOST,2L);
    curl_easy_setopt(c,CURLOPT_USERAGENT,gsai_cortex_CORTEX_DEFAULT_AGENT);
    curl_easy_setopt(c,CURLOPT_ACCEPT_ENCODING,"");
    curl_easy_setopt(c,CURLOPT_WRITEFUNCTION,gsai_cortex_curl_body_cb);
    curl_easy_setopt(c,CURLOPT_WRITEDATA,&b);
    CURLcode rc=curl_easy_perform(c);
    curl_easy_getinfo(c,CURLINFO_RESPONSE_CODE,&status);
    curl_easy_getinfo(c,CURLINFO_CONTENT_TYPE,&ctype);
    curl_easy_getinfo(c,CURLINFO_EFFECTIVE_URL,&effective);
    GSValue out=gsai_cortex_api->object();
    gsai_cortex_api->object_set(&out,"ok",gsai_cortex_api->boolean(rc==CURLE_OK&&status>=200&&status<300&&!b.overflow));
    gsai_cortex_api->object_set(&out,"status",gsai_cortex_api->number((double)status));
    gsai_cortex_api->object_set(&out,"url",gsai_cortex_str_value(effective?effective:url));
    gsai_cortex_api->object_set(&out,"content_type",gsai_cortex_str_value(ctype?ctype:""));
    gsai_cortex_api->object_set(&out,"body",gsai_cortex_str_value(b.body.p?b.body.p:""));
    gsai_cortex_api->object_set(&out,"bytes",gsai_cortex_api->number((double)b.body.n));
    gsai_cortex_api->object_set(&out,"error",gsai_cortex_str_value(b.overflow?"response exceeded 8 MiB limit":(rc==CURLE_OK?"":curl_easy_strerror(rc))));
    free(b.body.p); curl_easy_cleanup(c); return out;
}
static GSValue gsai_cortex_scrape_fn(GSValue *a,size_t n) {
    const char *url=gsai_cortex_arg_string(a,n,0); if(!url)return gsai_cortex_api->null();
    GSValue fetched=gsai_cortex_fetch_fn(a,n); GSValue out=gsai_cortex_api->object();
    GSValue ok=gsai_cortex_api->object_get(fetched,"ok");
    gsai_cortex_api->object_set(&out,"ok",gsai_cortex_api->boolean(gsai_cortex_api->truthy(ok)));
    gsai_cortex_api->object_set(&out,"status",gsai_cortex_api->object_get(fetched,"status"));
    gsai_cortex_api->object_set(&out,"url",gsai_cortex_api->object_get(fetched,"url"));
    gsai_cortex_api->object_set(&out,"content_type",gsai_cortex_api->object_get(fetched,"content_type"));
    GSValue body=gsai_cortex_api->object_get(fetched,"body"); const char *raw=gsai_cortex_api->cstring(body);
    char *text=gsai_cortex_html_to_text(raw?raw:"");
    gsai_cortex_api->object_set(&out,"html",body);
    gsai_cortex_api->object_set(&out,"text",gsai_cortex_str_value(text?text:""));
    gsai_cortex_api->object_set(&out,"tags",gsai_cortex_html_tags_fn(&body,1));
    gsai_cortex_api->object_set(&out,"tokens",gsai_cortex_tokenize_fn((GSValue[]){gsai_cortex_str_value(text?text:"")},1));
    gsai_cortex_api->object_set(&out,"bytes",gsai_cortex_api->object_get(fetched,"bytes"));
    gsai_cortex_api->object_set(&out,"error",gsai_cortex_api->object_get(fetched,"error"));
    free(text); return out;
}
static int gsai_cortex_read_file_bounded(const char *path,Buffer *b) {
    FILE *f=fopen(path,"rb"); if(!f)return 0;
    unsigned char chunk[8192]; size_t z; int ok=1;
    while((z=fread(chunk,1,sizeof chunk,f))>0) {
        if(z>gsai_cortex_CORTEX_BODY_LIMIT-b->n || !gsai_cortex_append_n(b,(const char*)chunk,z)){ok=0;break;}
    }
    if (ferror(f)) ok=0;
    fclose(f);
    if(!ok){free(b->p);memset(b,0,sizeof *b);} return ok;
}
static const char *gsai_cortex_extension_of(const char *path) {
    const char *slash=strrchr(path,'/'),*dot=strrchr(path,'.');
    return dot && (!slash||dot>slash) ? dot+1 : "";
}
static char *gsai_cortex_json_to_text(const char *s) {
    Buffer out={0};
    for(size_t i=0;s[i];) {
        if(isspace((unsigned char)s[i])||s[i]==','||s[i]==':'||s[i]=='{'||s[i]=='}'||s[i]=='['||s[i]==']') { i++; continue; }
        if(s[i]=='"') {
            i++; Buffer value={0}; int closed=0;
            while(s[i]) {
                unsigned char c=(unsigned char)s[i++];
                if(c=='"'){closed=1;break;}
                if(c=='\\'&&s[i]) {
                    char e=s[i++];
                    switch(e) {
                        case '"': case '\\': case '/': gsai_cortex_append_c(&value,e); break;
                        case 'n': gsai_cortex_append_c(&value,' '); break;
                        case 'r': case 't': case 'b': case 'f': gsai_cortex_append_c(&value,' '); break;
                        case 'u':
                            /* Keep non-ASCII escapes explicit rather than corrupting Unicode. */
                            if(isxdigit((unsigned char)s[i])&&isxdigit((unsigned char)s[i+1])&&
                               isxdigit((unsigned char)s[i+2])&&isxdigit((unsigned char)s[i+3])) {
                                gsai_cortex_append_s(&value,"\\u"); gsai_cortex_append_n(&value,s+i,4); i+=4;
                            } else gsai_cortex_append_c(&value,' ');
                            break;
                        default: gsai_cortex_append_c(&value,e); break;
                    }
                } else if(c<0x20) gsai_cortex_append_c(&value,' ');
                else gsai_cortex_append_c(&value,(char)c);
            }
            if(!closed){free(value.p);break;}
            size_t look=i; while(isspace((unsigned char)s[look]))look++;
            /* Object keys are followed by a colon; only collect string values. */
            if(s[look]!=':') {
                gsai_cortex_trim_buffer(&value);
                if(value.n){if(out.n)gsai_cortex_append_c(&out,' ');gsai_cortex_append_n(&out,value.p,value.n);}
            }
            free(value.p); continue;
        }
        size_t start=i;
        while(s[i]&&!isspace((unsigned char)s[i])&&s[i]!=','&&s[i]!=']'&&s[i]!='}'&&s[i]!='['&&s[i]!='{'&&s[i]!=':')i++;
        if(i>start) {
            size_t z=i-start;
            if(!gsai_cortex_ci_equal_n(s+start,z,"true")&&!gsai_cortex_ci_equal_n(s+start,z,"false")&&!gsai_cortex_ci_equal_n(s+start,z,"null")) {
                if (out.n) gsai_cortex_append_c(&out,' ');
                gsai_cortex_append_n(&out,s+start,z);
            }
        } else i++;
    }
    gsai_cortex_trim_buffer(&out);
    if(!out.p)return calloc(1,1);
    return out.p;
}
static GSValue gsai_cortex_json_text_fn(GSValue *a,size_t n) {
    const char *s=gsai_cortex_arg_string(a,n,0); if(!s)return gsai_cortex_api->null();
    char *p=gsai_cortex_json_to_text(s); if(!p)return gsai_cortex_api->null();
    GSValue v=gsai_cortex_str_value(p);free(p);return v;
}
static GSValue gsai_cortex_ingest_file_fn(GSValue *a,size_t n) {
    const char *path=gsai_cortex_arg_string(a,n,0); if(!path)return gsai_cortex_api->null();
    Buffer raw={0}; if(!gsai_cortex_read_file_bounded(path,&raw))return gsai_cortex_api->null();
    const char *ext=gsai_cortex_extension_of(path); char *clean=NULL;
    if(!strcasecmp(ext,"html")||!strcasecmp(ext,"htm")||!strcasecmp(ext,"xhtml"))
        clean=gsai_cortex_html_to_text(raw.p?raw.p:"");
    else if(!strcasecmp(ext,"json")||!strcasecmp(ext,"jsonl"))
        clean=gsai_cortex_json_to_text(raw.p?raw.p:"");
    else if(!strcasecmp(ext,"md")||!strcasecmp(ext,"markdown")||!strcasecmp(ext,"xml")||
            !strcasecmp(ext,"csv")||
            !strcasecmp(ext,"txt")||!strcasecmp(ext,"log")||!strcasecmp(ext,"yaml")||
            !strcasecmp(ext,"yml")||!strcasecmp(ext,"rst")||!strcasecmp(ext,"tsv"))
        clean=strdup(raw.p?raw.p:"");
    else { free(raw.p); return gsai_cortex_api->null(); }
    free(raw.p); if(!clean)return gsai_cortex_api->null();
    GSValue out=gsai_cortex_api->object();
    gsai_cortex_api->object_set(&out,"path",gsai_cortex_str_value(path));
    gsai_cortex_api->object_set(&out,"format",gsai_cortex_str_value(ext));
    gsai_cortex_api->object_set(&out,"text",gsai_cortex_str_value(clean));
    gsai_cortex_api->object_set(&out,"tokens",gsai_cortex_tokenize_fn((GSValue[]){gsai_cortex_str_value(clean)},1));
    gsai_cortex_api->object_set(&out,"bytes",gsai_cortex_api->number((double)strlen(clean)));
    free(clean); return out;
}
static int gsai_cortex_json_quote(Buffer *b,const char *s) {
    if(!gsai_cortex_append_c(b,'"'))return 0;
    for(const unsigned char *p=(const unsigned char*)s;*p;p++) {
        char tmp[7]; switch(*p) {
            case '"': if(!gsai_cortex_append_s(b,"\\\""))return 0; break;
            case '\\': if(!gsai_cortex_append_s(b,"\\\\"))return 0; break;
            case '\b': if(!gsai_cortex_append_s(b,"\\b"))return 0; break;
            case '\f': if(!gsai_cortex_append_s(b,"\\f"))return 0; break;
            case '\n': if(!gsai_cortex_append_s(b,"\\n"))return 0; break;
            case '\r': if(!gsai_cortex_append_s(b,"\\r"))return 0; break;
            case '\t': if(!gsai_cortex_append_s(b,"\\t"))return 0; break;
            default:
                if(*p<0x20){snprintf(tmp,sizeof tmp,"\\u%04x",*p);if(!gsai_cortex_append_s(b,tmp))return 0;}
                else if(!gsai_cortex_append_c(b,(char)*p))return 0;
        }
    }
    return gsai_cortex_append_c(b,'"');
}
static GSValue gsai_cortex_dataset_append_fn(GSValue *a,size_t n) {
    const char *path=gsai_cortex_arg_string(a,n,0),*text=gsai_cortex_arg_string(a,n,1);
    if(!path||!text||strlen(text)>gsai_cortex_CORTEX_BODY_LIMIT)return gsai_cortex_api->boolean(0);
    Buffer line={0};
    if(!gsai_cortex_append_s(&line,"{\"text\":")||!gsai_cortex_json_quote(&line,text)||
       !gsai_cortex_append_s(&line,",\"source\":")||!gsai_cortex_json_quote(&line,n>2&&gsai_cortex_arg_string(a,n,2)?gsai_cortex_arg_string(a,n,2):"manual")||
       !gsai_cortex_append_s(&line,",\"format\":\"text\"}\n")){free(line.p);return gsai_cortex_api->boolean(0);}
    FILE *f=fopen(path,"ab"); if(!f){free(line.p);return gsai_cortex_api->boolean(0);}
    size_t wrote=fwrite(line.p,1,line.n,f); int ok=wrote==line.n&&fclose(f)==0;
    if(wrote!=line.n)fclose(f);
    free(line.p); return gsai_cortex_api->boolean(ok);
}
static uint64_t gsai_cortex_random_u64(void) {
    gsai_cortex_rng_state ^= gsai_cortex_rng_state >> 12; gsai_cortex_rng_state ^= gsai_cortex_rng_state << 25; gsai_cortex_rng_state ^= gsai_cortex_rng_state >> 27;
    return gsai_cortex_rng_state * UINT64_C(2685821657736338717);
}
static void gsai_cortex_model_clear(void) {
    for(size_t i=0;i<vocab_n;i++)free(vocab[i].word);
    free(vocab); free(pairs); vocab=NULL; pairs=NULL;
    vocab_n=vocab_cap=pairs_n=pairs_cap=0;
}
static int gsai_cortex_vocab_id(const char *word,int create) {
    for(size_t i=0;i<vocab_n;i++)if(strcmp(vocab[i].word,word)==0)return (int)i;
    if(!create||vocab_n>=gsai_cortex_CORTEX_VOCAB_LIMIT)return -1;
    if(vocab_n==vocab_cap){size_t c=vocab_cap?vocab_cap*2:256;Word *p=realloc(vocab,c*sizeof *p);if(!p)return -1;vocab=p;vocab_cap=c;}
    vocab[vocab_n].word=strdup(word); if(!vocab[vocab_n].word)return -1;
    vocab[vocab_n].count=0; return (int)vocab_n++;
}
static void gsai_cortex_add_pair(uint32_t from,uint32_t to) {
    for(size_t i=0;i<pairs_n;i++)if(pairs[i].from==from&&pairs[i].to==to){if(pairs[i].count<UINT32_MAX)pairs[i].count++;return;}
    if(pairs_n>=gsai_cortex_CORTEX_PAIR_LIMIT)return;
    if(pairs_n==pairs_cap){size_t c=pairs_cap?pairs_cap*2:512;if(c>gsai_cortex_CORTEX_PAIR_LIMIT)c=gsai_cortex_CORTEX_PAIR_LIMIT;Pair*p=realloc(pairs,c*sizeof *p);if(!p)return;pairs=p;pairs_cap=c;}
    pairs[pairs_n++]=(Pair){from,to,1};
}
static GSValue gsai_cortex_train_fn(GSValue *a,size_t n) {
    const char *text=gsai_cortex_arg_string(a,n,0); if(!text)return gsai_cortex_api->null();
    gsai_cortex_model_clear(); GSValue toks=gsai_cortex_tokenize_fn(a,n); size_t count=gsai_cortex_api->array_count(toks);
    int prev=-1; size_t accepted=0;
    for(size_t i=0;i<count;i++) {
        GSValue v=gsai_cortex_api->array_get(toks,i); const char *w=gsai_cortex_api->cstring(v); if(!w)continue;
        int id=gsai_cortex_vocab_id(w,1); if(id<0)continue;
        if(vocab[id].count<UINT64_MAX)vocab[id].count++;
        if(prev>=0)gsai_cortex_add_pair((uint32_t)prev,(uint32_t)id);
        prev=id; accepted++;
    }
    GSValue out=gsai_cortex_api->object();
    gsai_cortex_api->object_set(&out,"tokens",gsai_cortex_api->number((double)accepted));
    gsai_cortex_api->object_set(&out,"vocabulary",gsai_cortex_api->number((double)vocab_n));
    gsai_cortex_api->object_set(&out,"transitions",gsai_cortex_api->number((double)pairs_n));
    gsai_cortex_api->object_set(&out,"ready",gsai_cortex_api->boolean(accepted>1&&pairs_n>0));
    gsai_cortex_api->object_set(&out,"kind",gsai_cortex_str_value("in-process weighted bigram baseline"));
    return out;
}
static int gsai_cortex_choose_next(uint32_t from) {
    uint64_t total=0;
    for(size_t i=0;i<pairs_n;i++)if(pairs[i].from==from)total+=pairs[i].count;
    if(!total)return -1;
    uint64_t pick=gsai_cortex_random_u64()%total;
    for(size_t i=0;i<pairs_n;i++)if(pairs[i].from==from) {
        if(pick<pairs[i].count)return (int)pairs[i].to;
        pick-=pairs[i].count;
    }
    return -1;
}
static GSValue gsai_cortex_generate_fn(GSValue *a,size_t n) {
    if(!vocab_n||!pairs_n)return gsai_cortex_api->null();
    const char *seed=n?gsai_cortex_arg_string(a,n,0):NULL;
    size_t limit=32;
    if(n>1&&a[1].type==V_NUMBER){double d=gsai_cortex_api->number_value(a[1]);if(d>=1&&d<=512)limit=(size_t)d;}
    int current=-1;
    if(seed&&*seed)current=gsai_cortex_vocab_id(seed,0);
    if(current<0) {
        uint64_t total=0;for(size_t i=0;i<vocab_n;i++)total+=vocab[i].count;
        if(!total)return gsai_cortex_api->null();
        uint64_t pick=gsai_cortex_random_u64()%total;
        for(size_t i=0;i<vocab_n;i++){if(pick<vocab[i].count){current=(int)i;break;}pick-=vocab[i].count;}
    }
    Buffer out={0};
    for(size_t step=0;step<limit&&current>=0;step++) {
        if(step&&!gsai_cortex_append_c(&out,' ')){free(out.p);return gsai_cortex_api->null();}
        if(!gsai_cortex_append_s(&out,vocab[current].word)){free(out.p);return gsai_cortex_api->null();}
        int next=gsai_cortex_choose_next((uint32_t)current);
        if (next<0) break;
        current=next;
    }
    GSValue v=gsai_cortex_str_value(out.p?out.p:"");free(out.p);return v;
}
static GSValue gsai_cortex_model_info_fn(GSValue *a,size_t n) {
    (void)a;(void)n;GSValue out=gsai_cortex_api->object();
    gsai_cortex_api->object_set(&out,"vocabulary",gsai_cortex_api->number((double)vocab_n));
    gsai_cortex_api->object_set(&out,"transitions",gsai_cortex_api->number((double)pairs_n));
    gsai_cortex_api->object_set(&out,"ready",gsai_cortex_api->boolean(vocab_n>1&&pairs_n>0));
    gsai_cortex_api->object_set(&out,"model_type",gsai_cortex_str_value("weighted bigram baseline"));
    return out;
}


/* Native numerical workspace: matrices are arrays of equally sized numeric arrays. */
#define gsai_cortex_CORTEX_MATRIX_LIMIT 1000000u
static int gsai_cortex_matrix_dims(GSValue m,size_t *rows,size_t *cols) {
    if(m.type!=V_ARRAY)return 0;
    size_t r=gsai_cortex_api->array_count(m), c=0;
    if(r>gsai_cortex_CORTEX_MATRIX_LIMIT)return 0;
    if(r){GSValue first=gsai_cortex_api->array_get(m,0);if(first.type!=V_ARRAY)return 0;c=gsai_cortex_api->array_count(first);}
    if(c && r>gsai_cortex_CORTEX_MATRIX_LIMIT/c)return 0;
    for(size_t i=0;i<r;i++){
        GSValue row=gsai_cortex_api->array_get(m,i);
        if(row.type!=V_ARRAY||gsai_cortex_api->array_count(row)!=c)return 0;
        for(size_t j=0;j<c;j++)if(gsai_cortex_api->array_get(row,j).type!=V_NUMBER)return 0;
    }
    *rows=r;*cols=c;return 1;
}
static GSValue gsai_cortex_matrix_make(size_t rows,size_t cols) {
    GSValue out=gsai_cortex_api->array();
    for(size_t i=0;i<rows;i++){
        GSValue row=gsai_cortex_api->array();
        for(size_t j=0;j<cols;j++)gsai_cortex_api->array_push(&row,gsai_cortex_api->number(0));
        gsai_cortex_api->array_push(&out,row);
    }
    return out;
}
static GSValue gsai_cortex_tensor_shape_fn(GSValue *a,size_t n) {
    size_t r=0,c=0;if(!n||!gsai_cortex_matrix_dims(a[0],&r,&c))return gsai_cortex_api->null();
    GSValue out=gsai_cortex_api->array();gsai_cortex_api->array_push(&out,gsai_cortex_api->number((double)r));gsai_cortex_api->array_push(&out,gsai_cortex_api->number((double)c));return out;
}
static GSValue gsai_cortex_tensor_zeros_fn(GSValue *a,size_t n) {
    if(n<2||a[0].type!=V_NUMBER||a[1].type!=V_NUMBER)return gsai_cortex_api->null();
    double rd=gsai_cortex_api->number_value(a[0]),cd=gsai_cortex_api->number_value(a[1]);
    if(rd<0||cd<0||rd>10000||cd>10000||rd!= (double)(size_t)rd||cd!=(double)(size_t)cd)return gsai_cortex_api->null();
    size_t r=(size_t)rd,c=(size_t)cd;if(c&&r>gsai_cortex_CORTEX_MATRIX_LIMIT/c)return gsai_cortex_api->null();
    return gsai_cortex_matrix_make(r,c);
}
static GSValue gsai_cortex_tensor_add_fn(GSValue *a,size_t n) {
    size_t ar,ac,br,bc;if(n<2||!gsai_cortex_matrix_dims(a[0],&ar,&ac)||!gsai_cortex_matrix_dims(a[1],&br,&bc)||ar!=br||ac!=bc)return gsai_cortex_api->null();
    GSValue out=gsai_cortex_matrix_make(ar,ac);
    for(size_t i=0;i<ar;i++)for(size_t j=0;j<ac;j++){
        GSValue av=gsai_cortex_api->array_get(gsai_cortex_api->array_get(a[0],i),j),bv=gsai_cortex_api->array_get(gsai_cortex_api->array_get(a[1],i),j);
        GSValue row=gsai_cortex_api->array_get(out,i);gsai_cortex_api->array_set(&row,j,gsai_cortex_api->number(gsai_cortex_api->number_value(av)+gsai_cortex_api->number_value(bv)));gsai_cortex_api->array_set(&out,i,row);
    }
    return out;
}
static GSValue gsai_cortex_tensor_matmul_fn(GSValue *a,size_t n) {
    size_t ar,ac,br,bc;if(n<2||!gsai_cortex_matrix_dims(a[0],&ar,&ac)||!gsai_cortex_matrix_dims(a[1],&br,&bc)||ac!=br)return gsai_cortex_api->null();
    if(ar&&bc>gsai_cortex_CORTEX_MATRIX_LIMIT/ar)return gsai_cortex_api->null();
    GSValue out=gsai_cortex_matrix_make(ar,bc);
    for(size_t i=0;i<ar;i++)for(size_t j=0;j<bc;j++){
        double sum=0;for(size_t k=0;k<ac;k++){
            GSValue av=gsai_cortex_api->array_get(gsai_cortex_api->array_get(a[0],i),k),bv=gsai_cortex_api->array_get(gsai_cortex_api->array_get(a[1],k),j);
            sum+=gsai_cortex_api->number_value(av)*gsai_cortex_api->number_value(bv);
        }
        GSValue row=gsai_cortex_api->array_get(out,i);gsai_cortex_api->array_set(&row,j,gsai_cortex_api->number(sum));gsai_cortex_api->array_set(&out,i,row);
    }
    return out;
}
static GSValue gsai_cortex_tensor_transpose_fn(GSValue *a,size_t n) {
    size_t r,c;if(!n||!gsai_cortex_matrix_dims(a[0],&r,&c))return gsai_cortex_api->null();
    GSValue out=gsai_cortex_matrix_make(c,r);
    for(size_t i=0;i<r;i++)for(size_t j=0;j<c;j++){
        GSValue v=gsai_cortex_api->array_get(gsai_cortex_api->array_get(a[0],i),j),row=gsai_cortex_api->array_get(out,j);
        gsai_cortex_api->array_set(&row,i,v);gsai_cortex_api->array_set(&out,j,row);
    }
    return out;
}
static GSValue gsai_cortex_tensor_dot_fn(GSValue *a,size_t n) {
    if(n<2||a[0].type!=V_ARRAY||a[1].type!=V_ARRAY)return gsai_cortex_api->null();
    size_t x=gsai_cortex_api->array_count(a[0]),y=gsai_cortex_api->array_count(a[1]);if(x!=y||x>gsai_cortex_CORTEX_MATRIX_LIMIT)return gsai_cortex_api->null();
    double sum=0;for(size_t i=0;i<x;i++){
        GSValue av=gsai_cortex_api->array_get(a[0],i),bv=gsai_cortex_api->array_get(a[1],i);
        if(av.type!=V_NUMBER||bv.type!=V_NUMBER)return gsai_cortex_api->null();
        sum+=gsai_cortex_api->number_value(av)*gsai_cortex_api->number_value(bv);
    }
    return gsai_cortex_api->number(sum);
}
static GSValue gsai_cortex_tensor_activation_mode_fn(GSValue *a,size_t n,int sigmoid) {
    if(!n)return gsai_cortex_api->null();
    GSValue in=a[0],out;
    if(in.type==V_NUMBER){
        double x=gsai_cortex_api->number_value(in);if(sigmoid)x=1.0/(1.0+exp(-x));else if(x<0)x=0;return gsai_cortex_api->number(x);
    }
    if(in.type!=V_ARRAY)return gsai_cortex_api->null();
    out=gsai_cortex_api->array();
    for(size_t i=0;i<gsai_cortex_api->array_count(in);i++){
        GSValue v=gsai_cortex_api->array_get(in,i);
        if(v.type==V_ARRAY){GSValue sub=gsai_cortex_api->array();for(size_t j=0;j<gsai_cortex_api->array_count(v);j++){
            GSValue q=gsai_cortex_api->array_get(v,j);if(q.type!=V_NUMBER)return gsai_cortex_api->null();double x=gsai_cortex_api->number_value(q);if(sigmoid)x=1.0/(1.0+exp(-x));else if(x<0)x=0;gsai_cortex_api->array_push(&sub,gsai_cortex_api->number(x));
        }gsai_cortex_api->array_push(&out,sub);}
        else {if(v.type!=V_NUMBER)return gsai_cortex_api->null();double x=gsai_cortex_api->number_value(v);if(sigmoid)x=1.0/(1.0+exp(-x));else if(x<0)x=0;gsai_cortex_api->array_push(&out,gsai_cortex_api->number(x));}
    }
    return out;
}
static GSValue gsai_cortex_tensor_relu_fn(GSValue *a,size_t n) { return gsai_cortex_tensor_activation_mode_fn(a,n,0); }
static GSValue gsai_cortex_tensor_sigmoid_fn(GSValue *a,size_t n) { return gsai_cortex_tensor_activation_mode_fn(a,n,1); }
static GSValue gsai_cortex_cortex_workspace_info_fn(GSValue *a,size_t n) {
    (void)a;(void)n;GSValue out=gsai_cortex_api->object();
    gsai_cortex_api->object_set(&out,"name",gsai_cortex_str_value("gs_cortex"));
    gsai_cortex_api->object_set(&out,"version",gsai_cortex_str_value("0.2.0"));
    gsai_cortex_api->object_set(&out,"runtime",gsai_cortex_str_value("native C"));
    gsai_cortex_api->object_set(&out,"external_ml_runtime",gsai_cortex_api->boolean(0));
    gsai_cortex_api->object_set(&out,"features",gsai_cortex_str_value("data ingestion, text preparation, numeric matrices, baseline text model"));
    gsai_cortex_api->object_set(&out,"note",gsai_cortex_str_value("Native workspace foundation; not yet a deep-learning framework"));
    return out;
}

static GSValue gsai_cortex_word_counts_fn(GSValue*a,size_t n){
    if(n<1||!gsai_cortex_api->cstring(a[0]))return gsai_cortex_api->null();
    GSValue tokens=gsai_cortex_tokenize_fn(a,n);if(tokens.type!=V_ARRAY)return gsai_cortex_api->null();size_t count=gsai_cortex_api->array_count(tokens);
    char **words=count?calloc(count,sizeof(*words)):NULL;size_t *freq=count?calloc(count,sizeof(*freq)):NULL;
    if(count&&(!words||!freq)){free(words);free(freq);return gsai_cortex_api->null();}size_t used=0;
    for(size_t i=0;i<count;i++){GSValue tv=gsai_cortex_api->array_get(tokens,i);const char *word=gsai_cortex_api->cstring(tv);if(!word)continue;size_t j=0;for(;j<used;j++)if(strcmp(words[j],word)==0)break;if(j<used){freq[j]++;continue;}words[used]=strdup(word);if(!words[used]){for(size_t k=0;k<used;k++)free(words[k]);free(words);free(freq);return gsai_cortex_api->null();}freq[used++]=1;}
    GSValue out=gsai_cortex_api->array();for(size_t i=0;i<used;i++){GSValue item=gsai_cortex_api->object();gsai_cortex_api->object_set(&item,"token",gsai_cortex_api->string(words[i]));gsai_cortex_api->object_set(&item,"count",gsai_cortex_api->number((double)freq[i]));gsai_cortex_api->array_push(&out,item);free(words[i]);}free(words);free(freq);return out;
}

GSValue gsai_init_cortex(const GSNativeAPI *native_api) {
    gsai_cortex_api=native_api;
    GSValue m=gsai_cortex_api->object();
    gsai_cortex_api->object_set(&m,"fetch",gsai_cortex_api->native(gsai_cortex_fetch_fn));
    gsai_cortex_api->object_set(&m,"scrape",gsai_cortex_api->native(gsai_cortex_scrape_fn));
    gsai_cortex_api->object_set(&m,"html_text",gsai_cortex_api->native(gsai_cortex_clean_html_fn));
    gsai_cortex_api->object_set(&m,"html_tags",gsai_cortex_api->native(gsai_cortex_html_tags_fn));
    gsai_cortex_api->object_set(&m,"clean_text",gsai_cortex_api->native(gsai_cortex_clean_text_fn));
    gsai_cortex_api->object_set(&m,"json_text",gsai_cortex_api->native(gsai_cortex_json_text_fn));
    gsai_cortex_api->object_set(&m,"tokenize",gsai_cortex_api->native(gsai_cortex_tokenize_fn));
    gsai_cortex_api->object_set(&m,"ingest_file",gsai_cortex_api->native(gsai_cortex_ingest_file_fn));
    gsai_cortex_api->object_set(&m,"dataset_append",gsai_cortex_api->native(gsai_cortex_dataset_append_fn));
    gsai_cortex_api->object_set(&m,"train",gsai_cortex_api->native(gsai_cortex_train_fn));
    gsai_cortex_api->object_set(&m,"generate",gsai_cortex_api->native(gsai_cortex_generate_fn));
    gsai_cortex_api->object_set(&m,"model_info",gsai_cortex_api->native(gsai_cortex_model_info_fn));

    GSValue data=gsai_cortex_api->object();
    gsai_cortex_api->object_set(&data,"fetch",gsai_cortex_api->native(gsai_cortex_fetch_fn));
    gsai_cortex_api->object_set(&data,"scrape",gsai_cortex_api->native(gsai_cortex_scrape_fn));
    gsai_cortex_api->object_set(&data,"html_text",gsai_cortex_api->native(gsai_cortex_clean_html_fn));
    gsai_cortex_api->object_set(&data,"html_tags",gsai_cortex_api->native(gsai_cortex_html_tags_fn));
    gsai_cortex_api->object_set(&data,"clean_text",gsai_cortex_api->native(gsai_cortex_clean_text_fn));
    gsai_cortex_api->object_set(&data,"json_text",gsai_cortex_api->native(gsai_cortex_json_text_fn));
    gsai_cortex_api->object_set(&data,"tokenize",gsai_cortex_api->native(gsai_cortex_tokenize_fn));
    gsai_cortex_api->object_set(&data,"word_counts",gsai_cortex_api->native(gsai_cortex_word_counts_fn));
    gsai_cortex_api->object_set(&data,"ingest_file",gsai_cortex_api->native(gsai_cortex_ingest_file_fn));
    gsai_cortex_api->object_set(&data,"dataset_append",gsai_cortex_api->native(gsai_cortex_dataset_append_fn));
    gsai_cortex_api->object_set(&m,"data",data);

    GSValue tensor=gsai_cortex_api->object();
    gsai_cortex_api->object_set(&tensor,"shape",gsai_cortex_api->native(gsai_cortex_tensor_shape_fn));
    gsai_cortex_api->object_set(&tensor,"zeros",gsai_cortex_api->native(gsai_cortex_tensor_zeros_fn));
    gsai_cortex_api->object_set(&tensor,"add",gsai_cortex_api->native(gsai_cortex_tensor_add_fn));
    gsai_cortex_api->object_set(&tensor,"matmul",gsai_cortex_api->native(gsai_cortex_tensor_matmul_fn));
    gsai_cortex_api->object_set(&tensor,"transpose",gsai_cortex_api->native(gsai_cortex_tensor_transpose_fn));
    gsai_cortex_api->object_set(&tensor,"dot",gsai_cortex_api->native(gsai_cortex_tensor_dot_fn));
    gsai_cortex_api->object_set(&tensor,"relu",gsai_cortex_api->native(gsai_cortex_tensor_relu_fn));
    gsai_cortex_api->object_set(&tensor,"sigmoid",gsai_cortex_api->native(gsai_cortex_tensor_sigmoid_fn));
    gsai_cortex_api->object_set(&m,"tensor",tensor);
    gsai_cortex_api->object_set(&m,"workspace",gsai_cortex_api->native(gsai_cortex_cortex_workspace_info_fn));
    return m;
}


GSValue greenServeFE_module_init(const GSNativeAPI *native_api) {
    GSValue root = native_api->object();
    native_api->object_set(&root, "array", gsai_init_array(native_api));
    native_api->object_set(&root, "neural", gsai_init_neural(native_api));
    native_api->object_set(&root, "optimizer", gsai_init_optimizer(native_api));
    native_api->object_set(&root, "dataset", gsai_init_dataset(native_api));
    native_api->object_set(&root, "learn", gsai_init_learn(native_api));
    native_api->object_set(&root, "autograd", gsai_init_autograd(native_api));
    native_api->object_set(&root, "checkpoint", gsai_init_checkpoint(native_api));
    native_api->object_set(&root, "cortex", gsai_init_cortex(native_api));
    return root;
}
